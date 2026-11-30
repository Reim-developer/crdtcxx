#include "crdtcxx/crdtcxx.hxx"

#include <gtest/gtest.h>

namespace {

crdt::path k(const char* a) { return {crdt::path_segment::key_of(a)}; }
crdt::path at(const char* a, std::size_t i) {
    return {crdt::path_segment::key_of(a), crdt::path_segment::index_of(i)};
}

std::string dump(crdt::doc& d) {
    std::string out;
    EXPECT_FALSE(d.dump(out));
    return out;
}

std::vector<std::uint8_t> save(crdt::doc& d) {
    std::vector<std::uint8_t> out;
    EXPECT_FALSE(d.save(out));
    return out;
}

std::vector<std::uint8_t> snapshot(crdt::doc& d) {
    std::vector<std::uint8_t> out;
    EXPECT_FALSE(d.snapshot(out));
    return out;
}

std::map<std::uint64_t, std::uint64_t> vec(crdt::doc& d) {
    std::map<std::uint64_t, std::uint64_t> out;
    EXPECT_FALSE(d.state_vector(out));
    return out;
}

std::vector<std::uint8_t> decode_hex(const char* hex) {
    std::vector<std::uint8_t> out;
    for (const char* p = hex; *p != '\0'; p += 2) {
        const auto nibble = [](char c) {
            if (c >= '0' && c <= '9') return c - '0';
            return c - 'a' + 10;
        };
        out.push_back(static_cast<std::uint8_t>((nibble(p[0]) << 4) |
                                                nibble(p[1])));
    }
    return out;
}

void sync_all(crdt::doc& a, crdt::doc& b) { EXPECT_FALSE(b.load(save(a))); }
void sync2(crdt::doc& a, crdt::doc& b) {
    sync_all(a, b);
    sync_all(b, a);
}

const std::error_code kBadData =
    crdt::make_error_code(crdt::errc::bad_data);
const std::error_code kInvalidArg =
    crdt::make_error_code(crdt::errc::invalid_argument);
const std::error_code kNeedsSnapshot =
    crdt::make_error_code(crdt::errc::needs_snapshot);
const std::error_code kTxOpen =
    crdt::make_error_code(crdt::errc::transaction_open);

// A doc with every node kind, for the round-trip tests.
void build_mixed(crdt::doc& d) {
    EXPECT_FALSE(d.put({}, "title", crdt::value{"Shopping"}));
    EXPECT_FALSE(d.make_list({}, "items"));
    EXPECT_FALSE(d.insert(k("items"), 0, crdt::value{std::int64_t{3}}));
    EXPECT_FALSE(d.insert(k("items"), 1, crdt::value{"bread"}));
    EXPECT_FALSE(d.put_counter({}, "views"));
    EXPECT_FALSE(d.increment(k("views"), 5));
    EXPECT_FALSE(d.make_text({}, "body"));
    EXPECT_FALSE(d.insert_text(k("body"), 0, "hello"));
    EXPECT_FALSE(d.make_map({}, "meta"));
    EXPECT_FALSE(d.put(k("meta"), "by", crdt::value{"bob"}));
}

}  // namespace

TEST(Snapshot, RoundTrip) {
    crdt::doc a(1);
    build_mixed(a);
    const std::vector<std::uint8_t> snap = snapshot(a);
    crdt::doc b(2);
    EXPECT_FALSE(b.load_snapshot(snap));
    EXPECT_EQ(dump(b), dump(a));
    EXPECT_EQ(vec(b), vec(a));
    EXPECT_EQ(b.op_count(), 0u);
    EXPECT_EQ(b.pending_count(), 0u);
    // A re-snapshot of the loaded doc is byte-identical: the load
    // restored every holder link, not just the visible state.
    std::vector<std::uint8_t> snap2;
    EXPECT_FALSE(b.snapshot(snap2));
    EXPECT_EQ(snap2, snap);
    // The snapshot is a new base: later incremental sync continues
    // from its frontier.
    EXPECT_FALSE(a.put({}, "extra", crdt::value{std::int64_t{1}}));
    std::vector<std::uint8_t> inc;
    EXPECT_FALSE(a.save_incremental(vec(b), inc));
    EXPECT_FALSE(b.load(inc));
    EXPECT_EQ(dump(b), dump(a));
    EXPECT_EQ(b.op_count(), 1u);
}

TEST(Snapshot, Atomicity) {
    crdt::doc a(1);
    build_mixed(a);
    const std::vector<std::uint8_t> snap = snapshot(a);
    const std::string before = dump(a);
    const std::map<std::uint64_t, std::uint64_t> vec_before = vec(a);
    const std::size_t ops_before = a.op_count();
    // Garbage, truncation, bad magic, bad version, trailing bytes.
    std::vector<std::vector<std::uint8_t>> bad = {
        {},
        {'x'},
        {'C', 'R', 'D', 'S'},
        {'C', 'R', 'D', 'T', 1, 0, 0, 0, 0, 0},  // op-log magic
        {'C', 'R', 'D', 'S', 2, 0},              // bad version
        std::vector<std::uint8_t>(snap.begin(), snap.begin() + 10),
        std::vector<std::uint8_t>(snap.begin(), snap.end() - 1),
    };
    std::vector<std::uint8_t> trailing = snap;
    trailing.push_back(0);
    bad.push_back(trailing);
    for (const auto& bytes : bad) {
        EXPECT_EQ(a.load_snapshot(bytes), kBadData);
        EXPECT_EQ(dump(a), before);
        EXPECT_EQ(vec(a), vec_before);
        EXPECT_EQ(a.op_count(), ops_before);
    }
    // Snapshot bytes are not an op log.
    crdt::doc d(4);
    EXPECT_EQ(d.load(snap), kBadData);
    EXPECT_EQ(d.op_count(), 0u);
    EXPECT_EQ(dump(d), "{}");
}

TEST(Snapshot, WhileTxOpen) {
    crdt::doc a(1);
    EXPECT_FALSE(a.put({}, "x", crdt::value{std::int64_t{1}}));
    auto tx = a.begin_transaction();
    EXPECT_FALSE(tx.put({}, "y", crdt::value{std::int64_t{2}}));
    // Reads see the pre-transaction state, and so does the snapshot.
    const std::vector<std::uint8_t> snap = snapshot(a);
    crdt::doc b(2);
    EXPECT_FALSE(b.load_snapshot(snap));
    EXPECT_EQ(dump(b), "{\"x\":1}");
    // load_snapshot while a transaction is open is refused: swapping
    // the impl would dangle the transaction's owner pointer.
    EXPECT_EQ(a.load_snapshot(snap), kTxOpen);
    EXPECT_EQ(dump(a), "{\"x\":1}");
    EXPECT_FALSE(tx.commit());
    EXPECT_EQ(dump(a), "{\"x\":1,\"y\":2}");
}

TEST(Snapshot, MirrorWithSnapshots) {
    crdt::doc a(1), b(2);
    build_mixed(a);
    sync_all(a, b);
    // One replica snapshots into a fresh doc; both keep syncing,
    // including concurrent transactions, and converge.
    crdt::doc c(3);
    EXPECT_FALSE(c.load_snapshot(snapshot(a)));
    EXPECT_EQ(dump(c), dump(a));
    auto txa = a.begin_transaction();
    EXPECT_FALSE(txa.put({}, "a-only", crdt::value{std::int64_t{1}}));
    EXPECT_FALSE(txa.increment(k("views"), 2));
    EXPECT_FALSE(txa.commit());
    auto txc = c.begin_transaction();
    EXPECT_FALSE(txc.insert_text(k("body"), 5, " world"));
    EXPECT_FALSE(txc.put({}, "c-only", crdt::value{std::int64_t{2}}));
    EXPECT_FALSE(txc.commit());
    EXPECT_FALSE(b.insert(k("items"), 0, crdt::value{std::int64_t{9}}));
    sync2(a, b);
    sync2(b, c);
    sync2(a, c);
    EXPECT_EQ(dump(a), dump(b));
    EXPECT_EQ(dump(b), dump(c));
    EXPECT_EQ(vec(a), vec(b));
    EXPECT_EQ(vec(b), vec(c));
}

TEST(Snapshot, CompactMidSync) {
    crdt::doc a(1), b(2);
    build_mixed(a);
    sync_all(a, b);
    // Compact one replica mid-sync, below a frontier both have passed.
    std::map<std::uint64_t, std::uint64_t> frontier;
    frontier[1] = 4;  // the first four ops (title, items, 2 inserts)
    EXPECT_FALSE(a.compact(frontier));
    EXPECT_LT(a.op_count(), 10u);
    EXPECT_EQ(dump(a), dump(b));
    // Both keep syncing and converge.
    EXPECT_FALSE(a.insert_text(k("body"), 5, "!"));
    EXPECT_FALSE(b.increment(k("views"), 1));
    sync2(a, b);
    EXPECT_EQ(dump(a), dump(b));
    EXPECT_EQ(vec(a), vec(b));
}

TEST(Snapshot, GroupAtomicPruning) {
    crdt::doc a(1);
    EXPECT_FALSE(a.put({}, "x", crdt::value{std::int64_t{1}}));  // (1,1)
    auto tx = a.begin_transaction();
    EXPECT_FALSE(tx.put({}, "y", crdt::value{std::int64_t{2}}));  // (2,1)
    EXPECT_FALSE(tx.put({}, "z", crdt::value{std::int64_t{3}}));  // (3,1)
    EXPECT_FALSE(tx.commit());
    EXPECT_EQ(a.op_count(), 3u);
    // The group straddles the frontier: (2,1) below, (3,1) above.
    // The singleton (1,1) is pruned; the whole group stays in the log.
    EXPECT_FALSE(a.compact({{1, 2}}));
    EXPECT_EQ(a.op_count(), 2u);
    EXPECT_EQ(dump(a), "{\"x\":1,\"y\":2,\"z\":3}");
    // The whole group below the frontier IS pruned.
    EXPECT_FALSE(a.compact({{1, 3}}));
    EXPECT_EQ(a.op_count(), 0u);
    EXPECT_EQ(dump(a), "{\"x\":1,\"y\":2,\"z\":3}");

    // A peer at the pruned frontier gets the group complete,
    // atomically, via incremental sync.
    crdt::doc f(1);
    EXPECT_FALSE(f.put({}, "x", crdt::value{std::int64_t{1}}));
    auto txf = f.begin_transaction();
    EXPECT_FALSE(txf.put({}, "y", crdt::value{std::int64_t{2}}));
    EXPECT_FALSE(txf.put({}, "z", crdt::value{std::int64_t{3}}));
    EXPECT_FALSE(txf.commit());
    EXPECT_FALSE(f.compact({{1, 1}}));  // prunes only the singleton
    EXPECT_EQ(f.op_count(), 2u);
    crdt::doc e(5);
    {
        crdt::doc pre(1);
        EXPECT_FALSE(pre.put({}, "x", crdt::value{std::int64_t{1}}));
        EXPECT_FALSE(e.load(save(pre)));
    }
    EXPECT_EQ(e.op_count(), 1u);
    std::vector<std::uint8_t> delta;
    EXPECT_FALSE(f.save_incremental(vec(e), delta));
    EXPECT_FALSE(e.load(delta));
    EXPECT_EQ(e.op_count(), 3u);
    EXPECT_EQ(dump(e), dump(f));
    EXPECT_EQ(dump(e), "{\"x\":1,\"y\":2,\"z\":3}");
}

TEST(Snapshot, CompactKeepsLwwWinner) {
    // Concurrent creates of the same key: the loser is an orphan.
    // Compacting below the frontier must drop the loser without
    // disconnecting the winner (the loser's holder link is stale:
    // the entry now points at the winner).
    crdt::doc a(1), b(2);
    EXPECT_FALSE(a.make_list({}, "l"));
    EXPECT_FALSE(b.make_list({}, "l"));
    sync2(a, b);  // both agree the winner is b's list
    EXPECT_FALSE(a.insert(k("l"), 0, crdt::value{std::int64_t{7}}));
    sync2(a, b);
    EXPECT_EQ(dump(a), "{\"l\":[7]}");
    EXPECT_EQ(dump(b), "{\"l\":[7]}");
    EXPECT_FALSE(a.compact(vec(a)));
    EXPECT_EQ(dump(a), "{\"l\":[7]}");
    EXPECT_FALSE(a.insert(k("l"), 1, crdt::value{std::int64_t{8}}));
    sync2(a, b);
    EXPECT_EQ(dump(a), "{\"l\":[7,8]}");
    EXPECT_EQ(dump(b), "{\"l\":[7,8]}");
}

TEST(Snapshot, NeedsSnapshot) {
    crdt::doc a(1), b(2);
    for (int i = 0; i < 10; ++i)
        EXPECT_FALSE(a.put({}, "key_" + std::to_string(i),
                           crdt::value{std::int64_t{i}}));
    sync_all(a, b);
    EXPECT_FALSE(a.compact(vec(a)));
    EXPECT_EQ(a.op_count(), 0u);
    // A peer behind the pruned frontier gets needs_snapshot, and
    // nothing is written.
    crdt::doc c(3);
    std::vector<std::uint8_t> inc;
    EXPECT_EQ(a.save_incremental(vec(c), inc), kNeedsSnapshot);
    EXPECT_TRUE(inc.empty());
    // Recovery: load the snapshot, then incremental sync continues.
    EXPECT_FALSE(c.load_snapshot(snapshot(a)));
    EXPECT_EQ(dump(c), dump(a));
    EXPECT_FALSE(a.put({}, "new", crdt::value{std::int64_t{1}}));
    EXPECT_FALSE(a.save_incremental(vec(c), inc));
    EXPECT_FALSE(c.load(inc));
    EXPECT_EQ(dump(c), dump(a));
    // A peer AT the frontier is fine (not behind it).
    EXPECT_FALSE(b.save_incremental(vec(b), inc));
    EXPECT_FALSE(a.save_incremental(vec(b), inc));
    EXPECT_FALSE(b.load(inc));
    EXPECT_EQ(dump(b), dump(a));
}

TEST(Snapshot, LateOpPrunedTombstone) {
    crdt::doc a(1), b(2);
    EXPECT_FALSE(a.make_list({}, "items"));
    for (int i = 0; i < 5; ++i)
        EXPECT_FALSE(a.insert(k("items"), static_cast<std::size_t>(i),
                              crdt::value{std::int64_t{i}}));
    sync_all(a, b);
    // O: insert after element 2, created before the tombstone.
    crdt::doc c(3);
    EXPECT_FALSE(c.load(save(a)));
    EXPECT_FALSE(c.insert(k("items"), 3, crdt::value{std::int64_t{99}}));
    std::vector<std::uint8_t> late_op;
    EXPECT_FALSE(c.save_incremental(vec(b), late_op));
    // Tombstone element 2 on a, sync the remove, then prune.
    EXPECT_FALSE(a.remove(at("items", 2)));
    std::vector<std::uint8_t> removed;
    EXPECT_FALSE(a.save_incremental(vec(b), removed));
    EXPECT_FALSE(b.load(removed));
    EXPECT_FALSE(a.compact(vec(a)));
    EXPECT_FALSE(b.compact(vec(b)));
    // O arrives after pruning (its lamport is above the frontier):
    // it applies against the tombstoned element's position instead
    // of waiting forever.
    EXPECT_FALSE(b.load(late_op));
    EXPECT_EQ(b.pending_count(), 0u);
    EXPECT_FALSE(a.load(late_op));
    EXPECT_EQ(a.pending_count(), 0u);
    EXPECT_EQ(dump(a), dump(b));
    EXPECT_EQ(dump(a), "{\"items\":[0,1,99,3,4]}");
}

TEST(Snapshot, DedupAfterCompact) {
    crdt::doc a(1);
    for (int i = 0; i < 5; ++i)
        EXPECT_FALSE(a.put({}, "key_" + std::to_string(i),
                           crdt::value{std::int64_t{i}}));
    const std::vector<std::uint8_t> old_save = save(a);
    const std::string before = dump(a);
    EXPECT_FALSE(a.compact(vec(a)));
    EXPECT_EQ(a.op_count(), 0u);
    // The old ops arrive again: all below the frontier, all ignored.
    EXPECT_FALSE(a.load(old_save));
    EXPECT_EQ(a.op_count(), 0u);
    EXPECT_EQ(a.pending_count(), 0u);
    EXPECT_EQ(dump(a), before);
}

TEST(Snapshot, CompactValidation) {
    crdt::doc a(1);
    EXPECT_FALSE(a.put({}, "x", crdt::value{std::int64_t{1}}));
    // Beyond our state vector for that actor.
    EXPECT_EQ(a.compact({{1, 99}}), kInvalidArg);
    EXPECT_EQ(a.op_count(), 1u);
    // An actor we have never seen.
    EXPECT_EQ(a.compact({{77, 1}}), kInvalidArg);
    EXPECT_EQ(a.op_count(), 1u);
    // Actor id 0 is reserved.
    EXPECT_EQ(a.compact({{0, 1}}), kInvalidArg);
    EXPECT_EQ(a.op_count(), 1u);
    // A valid frontier prunes; a second compact is a no-op success.
    EXPECT_FALSE(a.compact({{1, 1}}));
    EXPECT_EQ(a.op_count(), 0u);
    EXPECT_FALSE(a.compact({{1, 1}}));
    EXPECT_EQ(a.op_count(), 0u);
    EXPECT_EQ(dump(a), "{\"x\":1}");
}

TEST(Snapshot, PatchesDroppedByCompact) {
    crdt::doc a(1);
    EXPECT_FALSE(a.put({}, "x", crdt::value{std::int64_t{1}}));
    EXPECT_FALSE(a.put({}, "y", crdt::value{std::int64_t{2}}));
    // Undrained patches for the pruned ops are dropped: drain after
    // compacting returns only the post-compact changes.
    EXPECT_FALSE(a.compact(vec(a)));
    std::vector<crdt::patch> patches;
    EXPECT_FALSE(a.take_patches(patches));
    EXPECT_TRUE(patches.empty());
    // Draining BEFORE compacting preserves the patches.
    crdt::doc b(2);
    EXPECT_FALSE(b.put({}, "x", crdt::value{std::int64_t{1}}));
    std::vector<crdt::patch> before;
    EXPECT_FALSE(b.take_patches(before));
    EXPECT_EQ(before.size(), 1u);
    EXPECT_FALSE(b.compact(vec(b)));
    EXPECT_FALSE(b.take_patches(patches));
    EXPECT_TRUE(patches.empty());
    // A patch for an op ABOVE the frontier survives compacting.
    crdt::doc d(4);
    EXPECT_FALSE(d.put({}, "x", crdt::value{std::int64_t{1}}));
    EXPECT_FALSE(d.put({}, "y", crdt::value{std::int64_t{2}}));
    EXPECT_FALSE(d.compact({{4, 1}}));
    EXPECT_FALSE(d.take_patches(patches));
    EXPECT_EQ(patches.size(), 1u);
    EXPECT_EQ(patches[0].kind, crdt::patch_kind::put);
}

TEST(Snapshot, PrunedParentNoop) {
    crdt::doc a(1), b(2);
    EXPECT_FALSE(a.make_map({}, "m"));
    EXPECT_FALSE(a.put(k("m"), "x", crdt::value{std::int64_t{1}}));
    sync_all(a, b);
    // A removes the map; a concurrent put into it is created before
    // the remove is seen.
    crdt::doc c(3);
    EXPECT_FALSE(c.load(save(a)));
    EXPECT_FALSE(c.put(k("m"), "y", crdt::value{std::int64_t{2}}));
    std::vector<std::uint8_t> concurrent;
    EXPECT_FALSE(c.save_incremental(vec(b), concurrent));
    EXPECT_FALSE(a.remove(k("m")));
    std::vector<std::uint8_t> removed;
    EXPECT_FALSE(a.save_incremental(vec(b), removed));
    EXPECT_FALSE(b.load(removed));
    EXPECT_FALSE(a.compact(vec(a)));
    EXPECT_FALSE(b.compact(vec(b)));
    // The concurrent put lands in the pruned map: no visible
    // effect, no pending, and the op is recorded, not lost.
    EXPECT_FALSE(a.load(concurrent));
    EXPECT_EQ(a.pending_count(), 0u);
    EXPECT_EQ(dump(a), "{}");
    EXPECT_FALSE(b.load(concurrent));
    EXPECT_EQ(b.pending_count(), 0u);
    EXPECT_EQ(dump(b), dump(a));
}

TEST(Snapshot, SnapshotClearsPending) {
    crdt::doc a(1), b(2);
    EXPECT_FALSE(a.make_list({}, "l"));
    EXPECT_FALSE(a.insert(k("l"), 0, crdt::value{"x"}));
    // b receives only the insert (its parent list has not arrived).
    std::vector<std::uint8_t> only_insert;
    EXPECT_FALSE(a.save_incremental({{1, 1}}, only_insert));
    EXPECT_FALSE(b.load(only_insert));
    EXPECT_EQ(b.pending_count(), 1u);
    // A snapshot replaces the state: pending belonged to the old one.
    EXPECT_FALSE(b.load_snapshot(snapshot(a)));
    EXPECT_EQ(b.pending_count(), 0u);
    EXPECT_EQ(b.op_count(), 0u);
    EXPECT_EQ(dump(b), dump(a));
}

// Regression: a losing put's orphaned node keeps its holder link
// through a snapshot, so an op into the orphan stays invisible
// (and produces no patch) on a doc loaded from the snapshot.
TEST(Snapshot, OrphanHolderSurvivesSnapshot) {
    crdt::doc a(1), c(3);
    EXPECT_FALSE(c.make_list({}, "b"));
    EXPECT_FALSE(c.insert(k("b"), 0, crdt::value{42}));
    EXPECT_FALSE(a.put({}, "x", crdt::value{1}));
    EXPECT_FALSE(a.put({}, "y", crdt::value{2}));
    EXPECT_FALSE(a.put({}, "b", crdt::value{true}));  // wins over c's list
    crdt::doc d(4);
    sync_all(a, d);
    sync_all(c, d);
    EXPECT_EQ(dump(d), "{\"b\":true,\"x\":1,\"y\":2}");
    // Snapshot d into a fresh doc, then insert into the orphaned list.
    crdt::doc e(5);
    EXPECT_FALSE(e.load_snapshot(snapshot(d)));
    EXPECT_EQ(dump(e), dump(d));
    crdt::doc f(6);
    EXPECT_FALSE(f.load(save(c)));  // f has c's list, visible here
    EXPECT_FALSE(f.insert(k("b"), 1, crdt::value{43}));
    std::vector<std::uint8_t> into_orphan;
    EXPECT_FALSE(f.save_incremental(vec(e), into_orphan));
    // e's copy of c's list is an orphan; the insert lands there and
    // stays invisible: no patch, no dump change.
    std::vector<crdt::patch> patches;
    EXPECT_FALSE(e.take_patches(patches));
    EXPECT_TRUE(patches.empty());
    EXPECT_FALSE(e.load(into_orphan));
    EXPECT_EQ(e.pending_count(), 0u);
    EXPECT_EQ(dump(e), "{\"b\":true,\"x\":1,\"y\":2}");
    EXPECT_FALSE(e.take_patches(patches));
    EXPECT_TRUE(patches.empty());
}

// Randomized mirror: three docs, random ops, a snapshot into a fresh
// doc and a compact mid-way, then full sync. All dumps and state
// vectors must agree.
TEST(Snapshot, RandomizedMirror) {
    std::uint64_t rng_state = 0x123456789abcdefULL;
    const auto next_rand = [&]() {
        rng_state ^= rng_state << 13;
        rng_state ^= rng_state >> 7;
        rng_state ^= rng_state << 17;
        return rng_state;
    };
    crdt::doc docs[3] = {crdt::doc(1), crdt::doc(2), crdt::doc(3)};
    const auto sync_all3 = [&]() {
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j)
                if (i != j) sync_all(docs[i], docs[j]);
    };
    // Seed a shared shape.
    for (crdt::doc& d : docs) {
        EXPECT_FALSE(d.make_list({}, "l"));
        EXPECT_FALSE(d.make_text({}, "t"));
        EXPECT_FALSE(d.put_counter({}, "n"));
    }
    sync_all3();
    for (int round = 0; round < 60; ++round) {
        crdt::doc& d = docs[next_rand() % 3];
        const std::uint64_t r = next_rand() % 8;
        const std::string key = "k" + std::to_string(next_rand() % 5);
        switch (r) {
            case 0:
                EXPECT_FALSE(d.put({}, key,
                                   crdt::value{static_cast<std::int64_t>(
                                       next_rand() % 100)}));
                break;
            case 1: {
                std::string s;
                EXPECT_FALSE(d.dump(s));
                // Insert at a random visible index of the list.
                crdt::value v;
                EXPECT_FALSE(d.get(k("l"), v));
                const std::size_t n =
                    std::get<crdt::value::list>(v.data).size();
                EXPECT_FALSE(d.insert(
                    k("l"), next_rand() % (n + 1),
                    crdt::value{static_cast<std::int64_t>(next_rand() % 100)}));
                break;
            }
            case 2: {
                crdt::value v;
                EXPECT_FALSE(d.get(k("l"), v));
                const std::size_t n =
                    std::get<crdt::value::list>(v.data).size();
                if (n > 0) {
                    EXPECT_FALSE(d.remove(at("l", next_rand() % n)));
                }
                break;
            }
            case 3:
                EXPECT_FALSE(d.increment(
                    k("n"), static_cast<std::int64_t>(next_rand() % 7) - 3));
                break;
            case 4: {
                crdt::value v;
                EXPECT_FALSE(d.get(k("t"), v));
                const std::string& s = std::get<std::string>(v.data);
                const std::size_t n = s.size();
                const std::string run(1, static_cast<char>('a' + next_rand() % 26));
                EXPECT_FALSE(d.insert_text(k("t"), next_rand() % (n + 1), run));
                break;
            }
            case 5: {
                crdt::value v;
                EXPECT_FALSE(d.get(k("t"), v));
                const std::string& s = std::get<std::string>(v.data);
                if (!s.empty()) {
                    EXPECT_FALSE(
                        d.delete_text(k("t"), next_rand() % s.size(), 1));
                }
                break;
            }
            case 6: {
                auto tx = d.begin_transaction();
                EXPECT_FALSE(tx.put({}, key,
                                    crdt::value{static_cast<std::int64_t>(
                                        next_rand() % 100)}));
                EXPECT_FALSE(tx.increment(k("n"), 1));
                EXPECT_FALSE(tx.commit());
                break;
            }
            default:
                sync_all3();
                break;
        }
        if (round == 30) {
            // Mid-way: all three sync first, so they share one
            // vector — then a snapshot into a fresh doc and a
            // compact below that vector strand no peer (a peer
            // behind the snapshot frontier could only recover by
            // replacing its state, losing its own ops).
            sync_all3();
            crdt::doc fresh(4);
            EXPECT_FALSE(fresh.load_snapshot(snapshot(docs[0])));
            docs[0] = std::move(fresh);
            EXPECT_FALSE(docs[1].compact(vec(docs[1])));
        }
    }
    sync_all3();
    EXPECT_EQ(dump(docs[0]), dump(docs[1]));
    EXPECT_EQ(dump(docs[1]), dump(docs[2]));
    EXPECT_EQ(vec(docs[0]), vec(docs[1]));
    EXPECT_EQ(vec(docs[1]), vec(docs[2]));
    EXPECT_EQ(docs[0].pending_count(), 0u);
    EXPECT_EQ(docs[1].pending_count(), 0u);
    EXPECT_EQ(docs[2].pending_count(), 0u);
}

// Regression: a snapshot whose text node holds a non-string scalar
// must be rejected, not loaded into a doc whose dump then fails.
// The decoder used to accept any scalar tag for a list/text element,
// so a mutated snapshot (one bit-flip from a libFuzzer unit) loaded
// fine and its text element carried an int — dump() then threw
// std::bad_variant_access in the text renderer's std::get<std::string>
// and every read came back internal_error (found by CI's fuzz job).
// The same bytes live in fuzz/corpus/snapshot_text_scalar.hex and are
// covered by the corpus replay test; this test pins the rejection.
TEST(Snapshot, TextElementScalarRejected) {
    // The crashing libFuzzer input, as hex text (291 bytes).
    const std::vector<std::uint8_t> crash = decode_hex(
        "4352445301000100000003000000000000000400000000000000020000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000003000000010000006c03000000"
        "0000000003000000000000000001030000000000000003000000000000000100"
        "0000780100000000000000030000000000000000000201008000000000000100"
        "0000790200000000000000030000000000000000000202000000000000000300"
        "0000000000000300000000000000030000000000000000000000000000000001"
        "0000006c00000000000000000000000000000000010000000400000000000000"
        "0300000000000000000000000000000000000000000000000000020700000000"
        "000000");
    ASSERT_EQ(crash.size(), 291u);
    crdt::doc a(1);
    build_mixed(a);
    const std::string before = dump(a);
    const std::map<std::uint64_t, std::uint64_t> vec_before = vec(a);
    const std::size_t ops_before = a.op_count();
    EXPECT_EQ(a.load_snapshot(crash), kBadData);
    EXPECT_EQ(dump(a), before);
    EXPECT_EQ(vec(a), vec_before);
    EXPECT_EQ(a.op_count(), ops_before);

    // The same gap, one variant per rule the decoder now enforces:
    // a text element holding two code points, a text element holding
    // a child node, a text element holding invalid UTF-8, a map entry
    // holding a container tag in its scalar slot, and a list element
    // doing the same. None of these is a state a real doc can be in.
    const char* bad_hex[] = {
        // Text element with a 2-code-point string scalar ("ab").
        "435244530100010000000300000000000000040000000000000002000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000001000000010000006c03000000000000000300000000000000000103000000000000000300000000000000030000000000000003000000000000000300000000000000000000000000000000010000006c00000000000000000000000000000000010000000400000000000000030000000000000000000000000000000000000000000000000004020000006162",
        // Text element holding a child node.
        "435244530100010000000300000000000000050000000000000003000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000001000000010000006c03000000000000000300000000000000000103000000000000000300000000000000030000000000000003000000000000000300000000000000000000000000000000010000006c00000000000000000000000000000000010000000400000000000000030000000000000000000000000000000000000000000000000105000000000000000300000000000000050000000000000003000000000000000003000000000000000300000000000000000000000400000000000000030000000000000000000000",
        // Text element holding invalid UTF-8 (one 0x80 byte).
        "435244530100010000000300000000000000040000000000000002000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000001000000010000006c03000000000000000300000000000000000103000000000000000300000000000000030000000000000003000000000000000300000000000000000000000000000000010000006c000000000000000000000000000000000100000004000000000000000300000000000000000000000000000000000000000000000000040100000080",
        // Map entry with a container tag (map) in its scalar slot.
        "435244530100010000000300000000000000010000000000000001000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000001000000010000007801000000000000000300000000000000000005",
        // List element with a container tag (counter) in its scalar slot.
        "435244530100010000000300000000000000030000000000000002000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000001000000010000006c03000000000000000300000000000000000103000000000000000300000000000000030000000000000003000000000000000100000000000000000000000000000000010000006c00000000000000000000000000000000010000000400000000000000030000000000000000000000000000000000000000000000000007",
    };
    for (const char* hex : bad_hex) {
        const std::vector<std::uint8_t> bytes = decode_hex(hex);
        crdt::doc d(2);
        EXPECT_EQ(d.load_snapshot(bytes), kBadData);
        EXPECT_EQ(dump(d), "{}");
        EXPECT_EQ(d.op_count(), 0u);
    }

    // And the rule does not over-reject: a text element holding one
    // multi-byte code point round-trips through a snapshot.
    crdt::doc t(3);
    EXPECT_FALSE(t.make_text({}, "body"));
    EXPECT_FALSE(t.insert_text(k("body"), 0, "\xc3\xa9"));  // U+00E9, 2 bytes, 1 code point
    crdt::doc u(4);
    EXPECT_FALSE(u.load_snapshot(snapshot(t)));
    EXPECT_EQ(dump(u), dump(t));
}

// A compacted doc's snapshot still loads: compaction frees the
// payload of tombstoned text characters (their scalar becomes null),
// and the decoder must accept those husks — only the live characters
// are ever rendered. (The first version of the text-scalar rule above
// rejected every non-string text scalar, and RandomizedMirror caught
// it: a compacted peer's snapshot would not load.)
TEST(Snapshot, CompactedTextSnapshotLoads) {
    crdt::doc a(1);
    EXPECT_FALSE(a.make_text({}, "body"));
    EXPECT_FALSE(a.insert_text(k("body"), 0, "hello"));
    EXPECT_FALSE(a.delete_text(k("body"), 0, 2));  // tombstone "he"
    EXPECT_FALSE(a.compact(vec(a)));
    crdt::doc b(2);
    EXPECT_FALSE(b.load_snapshot(snapshot(a)));
    EXPECT_EQ(dump(b), "{\"body\":\"llo\"}");
}
