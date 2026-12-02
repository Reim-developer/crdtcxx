// sync_session: the convergence loop over a user transport.
// These tests pump two sessions against each other through an
// in-memory pipe, including duplicate, reordered, and dropped
// delivery, and the snapshot fallback for a peer left behind
// by a compaction.

#include <crdtcxx/crdtcxx.hxx>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace {

using crdt::doc;
using crdt::sync_session;

std::string dump_of(doc& d) {
    std::string out;
    EXPECT_FALSE(d.dump(out));
    return out;
}

struct pipe_stats {
    int hellos = 0;
    int updates = 0;
    int snapshots = 0;
    int dones = 0;
    int delivered = 0;
};

void count_kind(const std::vector<std::uint8_t>& msg, pipe_stats& s) {
    if (msg.empty()) return;
    switch (msg[0]) {
        case 1: ++s.hellos; break;
        case 2: ++s.updates; break;
        case 3: ++s.snapshots; break;
        case 4: ++s.dones; break;
        default: break;
    }
}

// Move messages between two sessions until both converge or
// the pipe runs dry. Returns false on any session error.
bool pump(sync_session& a, sync_session& b, pipe_stats& stats,
          int max_rounds = 200) {
    std::vector<std::uint8_t> msg;
    for (int round = 0; round < max_rounds; ++round) {
        bool moved = false;
        while (a.take_outgoing(msg)) {
            count_kind(msg, stats);
            ++stats.delivered;
            if (b.deliver(msg)) return false;
            moved = true;
        }
        while (b.take_outgoing(msg)) {
            count_kind(msg, stats);
            ++stats.delivered;
            if (a.deliver(msg)) return false;
            moved = true;
        }
        if (a.converged() && b.converged()) return true;
        if (!moved) return a.converged() && b.converged();
    }
    return a.converged() && b.converged();
}

bool start_both(sync_session& a, sync_session& b) {
    return !a.start() && !b.start();
}

}  // namespace

TEST(SyncSession, BasicConverge) {
    doc alice(1), bob(2);
    ASSERT_FALSE(alice.put({}, "title", crdt::value{"Shopping"}));
    ASSERT_FALSE(alice.make_list({}, "items"));
    ASSERT_FALSE(alice.insert({crdt::path_segment::key_of("items")}, 0,
                              crdt::value{"milk"}));

    sync_session sa(alice), sb(bob);
    ASSERT_TRUE(start_both(sa, sb));
    pipe_stats stats;
    ASSERT_TRUE(pump(sa, sb, stats));
    EXPECT_TRUE(sa.converged());
    EXPECT_TRUE(sb.converged());
    EXPECT_EQ(dump_of(alice), dump_of(bob));
    EXPECT_GE(stats.updates, 1);
    EXPECT_GE(stats.dones, 2);
}

TEST(SyncSession, EmptyDocsConverge) {
    doc alice(1), bob(2);
    sync_session sa(alice), sb(bob);
    ASSERT_TRUE(start_both(sa, sb));
    pipe_stats stats;
    ASSERT_TRUE(pump(sa, sb, stats));
    EXPECT_EQ(stats.updates, 0);
    EXPECT_EQ(stats.snapshots, 0);
}

TEST(SyncSession, ConcurrentEditsConverge) {
    doc alice(1), bob(2);
    ASSERT_FALSE(alice.make_list({}, "items"));
    ASSERT_FALSE(alice.put_counter({}, "views"));
    sync_session sa(alice), sb(bob);
    ASSERT_TRUE(start_both(sa, sb));
    pipe_stats stats;
    ASSERT_TRUE(pump(sa, sb, stats));

    // Both sides edit offline: list inserts and counter bumps.
    const crdt::path items{crdt::path_segment::key_of("items")};
    ASSERT_FALSE(alice.insert(items, 0, crdt::value{"eggs"}));
    ASSERT_FALSE(bob.insert(items, 0, crdt::value{"milk"}));
    ASSERT_FALSE(alice.increment({"views"}, 3));
    ASSERT_FALSE(bob.increment({"views"}, 4));
    ASSERT_FALSE(alice.increment({"views"}, 10));

    ASSERT_TRUE(pump(sa, sb, stats));
    EXPECT_EQ(dump_of(alice), dump_of(bob));
    EXPECT_NE(dump_of(alice).find("counter(17)"), std::string::npos);
}

TEST(SyncSession, SnapshotFallbackForLaggingPeer) {
    doc alice(1), bob(2);
    ASSERT_FALSE(alice.put({}, "note", crdt::value{"hello"}));
    sync_session sa(alice), sb(bob);
    ASSERT_TRUE(start_both(sa, sb));
    pipe_stats stats;
    ASSERT_TRUE(pump(sa, sb, stats));

    // Bob goes offline. Alice edits and compacts at her full
    // frontier; Bob edits too. On reconnect Bob is behind
    // Alice's pruned frontier, so the session must fall back
    // to a snapshot.
    for (int i = 0; i < 50; ++i)
        ASSERT_FALSE(alice.put({}, "rev", crdt::value{std::int64_t{i}}));
    std::map<std::uint64_t, std::uint64_t> frontier;
    ASSERT_FALSE(alice.state_vector(frontier));
    ASSERT_FALSE(alice.compact(frontier));
    ASSERT_FALSE(bob.put({}, "tag", crdt::value{"urgent"}));

    stats = pipe_stats{};
    ASSERT_TRUE(pump(sa, sb, stats));
    EXPECT_GE(stats.snapshots, 1);
    EXPECT_EQ(dump_of(alice), dump_of(bob));
}

TEST(SyncSession, DuplicateAndReorderedDelivery) {
    doc alice(1), bob(2);
    ASSERT_FALSE(alice.make_list({}, "items"));
    const crdt::path items{crdt::path_segment::key_of("items")};
    for (int i = 0; i < 20; ++i)
        ASSERT_FALSE(alice.insert(items, static_cast<std::size_t>(i),
                                  crdt::value{std::int64_t{i}}));
    ASSERT_FALSE(bob.put({}, "tag", crdt::value{"weekly"}));

    sync_session sa(alice), sb(bob);
    ASSERT_TRUE(start_both(sa, sb));

    // Chaos pipe: collect every outgoing message, deliver them
    // shuffled, each twice. Repeat until quiescent.
    std::mt19937 rng(42);
    std::vector<std::uint8_t> msg;
    for (int round = 0; round < 100; ++round) {
        std::vector<std::pair<sync_session*, std::vector<std::uint8_t>>>
            pool;
        while (sa.take_outgoing(msg)) pool.emplace_back(&sb, msg);
        while (sb.take_outgoing(msg)) pool.emplace_back(&sa, msg);
        if (pool.empty()) break;
        std::shuffle(pool.begin(), pool.end(), rng);
        for (auto& [dst, m] : pool) {
            ASSERT_FALSE(dst->deliver(m));
            ASSERT_FALSE(dst->deliver(m));  // duplicate
        }
        if (sa.converged() && sb.converged()) break;
    }
    EXPECT_TRUE(sa.converged());
    EXPECT_TRUE(sb.converged());
    EXPECT_EQ(alice.pending_count(), 0u);
    EXPECT_EQ(bob.pending_count(), 0u);
    EXPECT_EQ(dump_of(alice), dump_of(bob));
}

TEST(SyncSession, LostMessageRecoversOnReannounce) {
    doc alice(1), bob(2);
    ASSERT_FALSE(alice.put({}, "note", crdt::value{"hello"}));
    sync_session sa(alice), sb(bob);
    ASSERT_TRUE(start_both(sa, sb));

    // Deliver hellos, then drop Alice's update on the floor.
    std::vector<std::uint8_t> msg;
    ASSERT_TRUE(sa.take_outgoing(msg));
    ASSERT_FALSE(sb.deliver(msg));  // hello
    ASSERT_TRUE(sb.take_outgoing(msg));
    ASSERT_FALSE(sa.deliver(msg));  // hello
    ASSERT_TRUE(sa.take_outgoing(msg));  // update: dropped
    EXPECT_EQ(msg[0], 2);
    EXPECT_FALSE(sb.converged());

    // Re-announcing restarts the exchange and recovers.
    ASSERT_TRUE(start_both(sa, sb));
    pipe_stats stats;
    ASSERT_TRUE(pump(sa, sb, stats));
    EXPECT_EQ(dump_of(alice), dump_of(bob));
}

TEST(SyncSession, MalformedMessagesAreBadData) {
    doc alice(1), bob(2);
    ASSERT_FALSE(alice.put({}, "note", crdt::value{"hello"}));
    sync_session sa(alice), sb(bob);
    ASSERT_TRUE(start_both(sa, sb));

    const std::vector<std::uint8_t> empty;
    EXPECT_EQ(sb.deliver(empty), crdt::errc::bad_data);
    const std::vector<std::uint8_t> unknown_kind{99, 1, 2, 3};
    EXPECT_EQ(sb.deliver(unknown_kind), crdt::errc::bad_data);
    const std::vector<std::uint8_t> truncated_hello{1, 5, 0};
    EXPECT_EQ(sb.deliver(truncated_hello), crdt::errc::bad_data);
    // Hello with a duplicate actor entry.
    std::vector<std::uint8_t> dup_hello{1, 2, 0, 0, 0};
    for (int i = 0; i < 2; ++i) {
        dup_hello.insert(dup_hello.end(), {7, 0, 0, 0, 0, 0, 0, 0});
        dup_hello.insert(dup_hello.end(), {3, 0, 0, 0, 0, 0, 0, 0});
    }
    EXPECT_EQ(sb.deliver(dup_hello), crdt::errc::bad_data);
    // Hello with trailing garbage.
    std::vector<std::uint8_t> trailing{1, 0, 0, 0, 0, 0xFF};
    EXPECT_EQ(sb.deliver(trailing), crdt::errc::bad_data);
    const std::vector<std::uint8_t> bad_update{2, 0xDE, 0xAD};
    EXPECT_EQ(sb.deliver(bad_update), crdt::errc::bad_data);
    const std::vector<std::uint8_t> bad_snapshot{3, 0xDE, 0xAD};
    EXPECT_EQ(sb.deliver(bad_snapshot), crdt::errc::bad_data);

    // The session survives and still converges.
    pipe_stats stats;
    ASSERT_TRUE(pump(sa, sb, stats));
    EXPECT_EQ(dump_of(alice), dump_of(bob));
}

TEST(SyncSession, StaleSnapshotReannounces) {
    doc alice(1), bob(2);
    ASSERT_FALSE(alice.put({}, "note", crdt::value{"v1"}));
    std::vector<std::uint8_t> stale_snap;
    ASSERT_FALSE(alice.snapshot(stale_snap));

    // Bob applies Alice's ops, edits further, and compacts:
    // his absorbed frontier is now past the snapshot's.
    std::vector<std::uint8_t> full;
    ASSERT_FALSE(alice.save(full));
    ASSERT_FALSE(bob.load(full));
    ASSERT_FALSE(bob.put({}, "note", crdt::value{"v2"}));
    std::map<std::uint64_t, std::uint64_t> frontier;
    ASSERT_FALSE(bob.state_vector(frontier));
    ASSERT_FALSE(bob.compact(frontier));

    sync_session sa(alice), sb(bob);
    std::vector<std::uint8_t> msg;
    msg.push_back(3);
    msg.insert(msg.end(), stale_snap.begin(), stale_snap.end());
    // Not an error: the session re-announces so the peer
    // recomputes against the current vector.
    EXPECT_FALSE(sb.deliver(msg));
    ASSERT_TRUE(sb.take_outgoing(msg));
    EXPECT_EQ(msg[0], 1);  // hello

    ASSERT_TRUE(start_both(sa, sb));
    pipe_stats stats;
    ASSERT_TRUE(pump(sa, sb, stats));
    EXPECT_EQ(dump_of(alice), dump_of(bob));
}

TEST(SyncSession, LocalEditAfterConvergenceResumes) {
    doc alice(1), bob(2);
    ASSERT_FALSE(alice.put({}, "a", crdt::value{std::int64_t{1}}));
    sync_session sa(alice), sb(bob);
    ASSERT_TRUE(start_both(sa, sb));
    pipe_stats stats;
    ASSERT_TRUE(pump(sa, sb, stats));
    ASSERT_TRUE(sa.converged());

    ASSERT_FALSE(alice.put({}, "b", crdt::value{std::int64_t{2}}));
    EXPECT_FALSE(sa.converged());
    ASSERT_TRUE(pump(sa, sb, stats));
    EXPECT_EQ(dump_of(alice), dump_of(bob));
}

namespace {

// A blocking in-memory pipe for run_sync: two queues, one per
// direction.
struct blocking_pipe {
    std::mutex mu;
    std::condition_variable cv;
    std::deque<std::vector<std::uint8_t>> queues[2];

    crdt::sync_transport side(int me) {
        crdt::sync_transport t;
        t.send = [this, me](const std::uint8_t* data, std::size_t n) {
            {
                std::lock_guard<std::mutex> lock(mu);
                queues[1 - me].emplace_back(data, data + n);
            }
            cv.notify_all();
            return std::error_code{};
        };
        t.receive = [this, me](std::vector<std::uint8_t>& out) {
            std::unique_lock<std::mutex> lock(mu);
            cv.wait(lock, [this, me] { return !queues[me].empty(); });
            out = std::move(queues[me].front());
            queues[me].pop_front();
            return std::error_code{};
        };
        return t;
    }
};

}  // namespace

TEST(SyncSession, RunSyncOverBlockingPipe) {
    doc alice(1), bob(2);
    ASSERT_FALSE(alice.put({}, "note", crdt::value{"hello"}));
    ASSERT_FALSE(bob.put({}, "tag", crdt::value{"weekly"}));

    sync_session sa(alice), sb(bob);
    blocking_pipe p;
    auto ta = p.side(0);
    auto tb = p.side(1);
    std::error_code ea, eb;
    std::thread t([&] { eb = crdt::run_sync(sb, tb); });
    ea = crdt::run_sync(sa, ta);
    t.join();
    EXPECT_FALSE(ea);
    EXPECT_FALSE(eb);
    EXPECT_TRUE(sa.converged());
    EXPECT_TRUE(sb.converged());
    EXPECT_EQ(dump_of(alice), dump_of(bob));
}

TEST(SyncSession, RunSyncPropagatesTransportError) {
    doc alice(1);
    sync_session sa(alice);
    crdt::sync_transport t;
    const std::error_code boom =
        std::make_error_code(std::errc::connection_reset);
    t.send = [boom](const std::uint8_t*, std::size_t) { return boom; };
    t.receive = [](std::vector<std::uint8_t>&) {
        return std::error_code{};
    };
    EXPECT_EQ(crdt::run_sync(sa, t), boom);
}

TEST(SyncSession, SyncDocBackedSession) {
    crdt::sync_doc alice(1);
    ASSERT_FALSE(alice.put_counter({}, "views"));
    doc bob(2);
    sync_session sa(alice), sb(bob);
    ASSERT_TRUE(start_both(sa, sb));

    // Another thread edits Alice's doc through sync_doc while
    // the main thread pumps the session.
    std::atomic<bool> edit_failed{false};
    std::thread editor([&] {
        for (int i = 0; i < 100; ++i)
            if (alice.increment({"views"}, 1)) edit_failed = true;
    });
    pipe_stats stats;
    std::vector<std::uint8_t> msg;
    for (int round = 0; round < 1000; ++round) {
        while (sa.take_outgoing(msg)) ASSERT_FALSE(sb.deliver(msg));
        while (sb.take_outgoing(msg)) ASSERT_FALSE(sa.deliver(msg));
        if (sa.converged() && sb.converged()) break;
    }
    editor.join();
    EXPECT_FALSE(edit_failed.load());
    ASSERT_TRUE(pump(sa, sb, stats));
    std::string da;
    ASSERT_FALSE(alice.dump(da));
    EXPECT_EQ(da, dump_of(bob));
    EXPECT_NE(da.find("counter(100)"), std::string::npos);
}
