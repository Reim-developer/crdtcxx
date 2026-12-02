#include <crdtcxx/crdtcxx.hxx>

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace crdt;

std::string dump_of(const sync_doc& d) {
    std::string out;
    EXPECT_FALSE(d.dump(out));
    return out;
}

}  // namespace

TEST(SyncDoc, ConcurrentIncrementsAllLand) {
    sync_doc d(1);
    ASSERT_FALSE(d.put_counter({}, "n"));
    constexpr int kThreads = 8;
    constexpr int kEach = 250;
    std::vector<std::thread> threads;
    std::atomic<int> failures{0};
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&] {
            for (int i = 0; i < kEach; ++i)
                if (d.increment({"n"}, 1)) ++failures;
        });
    }
    for (auto& th : threads) th.join();
    EXPECT_EQ(failures.load(), 0);
    EXPECT_EQ(dump_of(d),
              "{\"n\":counter(" + std::to_string(kThreads * kEach) + ")}");
}

TEST(SyncDoc, ConcurrentWritersAndReaders) {
    sync_doc d(1);
    ASSERT_FALSE(d.make_map({}, "m"));
    std::atomic<bool> stop{false};
    std::atomic<int> failures{0};
    std::thread reader([&] {
        while (!stop.load()) {
            std::string out;
            if (d.dump(out)) ++failures;
        }
    });
    std::vector<std::thread> writers;
    for (int t = 0; t < 4; ++t) {
        writers.emplace_back([&, t] {
            for (int i = 0; i < 100; ++i) {
                const std::string key =
                    "k" + std::to_string(t) + "_" + std::to_string(i);
                if (d.put({"m"}, key, value{std::int64_t{i}})) ++failures;
            }
        });
    }
    for (auto& th : writers) th.join();
    stop.store(true);
    reader.join();
    EXPECT_EQ(failures.load(), 0);
    EXPECT_EQ(d.op_count(), 401u);
}

TEST(SyncDoc, SyncBetweenSharedDocs) {
    sync_doc a(1), b(2);
    ASSERT_FALSE(a.make_list({}, "items"));
    ASSERT_FALSE(a.insert({"items"}, 0, value{"one"}));
    std::map<std::uint64_t, std::uint64_t> seen;
    ASSERT_FALSE(b.state_vector(seen));
    std::vector<std::uint8_t> delta;
    ASSERT_FALSE(a.save_incremental(seen, delta));
    ASSERT_FALSE(b.load(delta));
    EXPECT_EQ(dump_of(a), dump_of(b));
    std::vector<std::uint8_t> snap;
    ASSERT_FALSE(a.snapshot(snap));
    sync_doc c(3);
    ASSERT_FALSE(c.load_snapshot(snap));
    EXPECT_EQ(dump_of(c), dump_of(a));
}

TEST(SyncDoc, TransactionSerializesAgainstOtherThreads) {
    sync_doc d(1);
    ASSERT_FALSE(d.make_map({}, "m"));
    std::atomic<bool> committed{false};
    std::atomic<bool> tx_open{false};
    std::thread other([&] {
        // Wait until the transaction is open and staged, then
        // dump: the dump must block on the transaction's lock
        // and observe both staged entries at once. (Starting
        // the dump before the transaction opens would race
        // the lock acquisition itself.)
        while (!tx_open.load()) std::this_thread::yield();
        std::string out;
        EXPECT_FALSE(d.dump(out));
        EXPECT_EQ(out, "{\"m\":{\"x\":1,\"y\":2}}");
        committed.store(true);
    });
    {
        sync_transaction tx = d.begin_transaction();
        ASSERT_FALSE(tx.put({"m"}, "x", value{std::int64_t{1}}));
        ASSERT_FALSE(tx.put({"m"}, "y", value{std::int64_t{2}}));
        tx_open.store(true);
        // Give the other thread its chance to block on the lock.
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        EXPECT_FALSE(committed.load());
        ASSERT_FALSE(tx.commit());
    }
    other.join();
    EXPECT_TRUE(committed.load());
}

TEST(SyncDoc, WithLockRunsCompoundWorkAtomically) {
    sync_doc d(1);
    ASSERT_FALSE(d.put_counter({}, "n"));
    const std::int64_t before = d.with_lock([](doc& raw) {
        value v;
        EXPECT_FALSE(raw.get({"n"}, v));
        EXPECT_FALSE(raw.increment({"n"}, 5));
        return std::get<counter_value>(v.data).value;
    });
    EXPECT_EQ(before, 0);
    EXPECT_EQ(dump_of(d), "{\"n\":counter(5)}");
}

TEST(SyncDoc, MoveKeepsState) {
    sync_doc d(1);
    ASSERT_FALSE(d.put({}, "a", value{std::int64_t{1}}));
    sync_doc moved(std::move(d));
    EXPECT_EQ(dump_of(moved), "{\"a\":1}");
    sync_doc assigned(2);
    assigned = std::move(moved);
    EXPECT_EQ(dump_of(assigned), "{\"a\":1}");
}
