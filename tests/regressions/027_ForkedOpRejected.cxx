// 027_ForkedOpRejected: an op that forks its actor's chain
// must be rejected, not applied.
//
// Bug: the chain check only required an op's predecessor to
// exist, not to be the actor's chain head. Corrupted bytes
// could therefore fork an actor's chain: an op whose lamport
// was mutated to a huge value applied on one replica and
// jumped its state-vector watermark past a sibling op the
// replica never saw, so two replicas reported equal vectors
// (converged) with different visible state. Found by the
// session fuzzer in CI on the v0.11.0 tag.
//
// Fix: ops carry a hash of their record and name their
// predecessor by lamport and hash; an op applies only on top
// of its actor's exact chain head. A predecessor below the
// head, or at the head's lamport with a different hash, is a
// fork: the op is dropped and load() reports bad_data.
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

std::vector<std::uint8_t> save_of(crdt::doc& d) {
    std::vector<std::uint8_t> out;
    EXPECT_FALSE(d.save(out));
    return out;
}

std::vector<std::uint8_t> save_above(crdt::doc& d,
                                     std::uint64_t actor,
                                     std::uint64_t lamport) {
    std::vector<std::uint8_t> out;
    EXPECT_FALSE(d.save_incremental({{actor, {lamport, 0}}}, out));
    return out;
}

crdt::state_vector vec_of(crdt::doc& d) {
    crdt::state_vector out;
    EXPECT_FALSE(d.state_vector(out));
    return out;
}

const std::error_code kBadData =
    crdt::make_error_code(crdt::errc::bad_data);

}  // namespace

TEST(Regression027, ForkedOpsAreRejected) {
    // The honest chain: three ops from actor 1.
    crdt::doc a(1);
    ASSERT_FALSE(a.put({}, "note", crdt::value{"one"}));
    ASSERT_FALSE(a.put({}, "note", crdt::value{"two"}));
    ASSERT_FALSE(a.put({}, "other", crdt::value{std::int64_t{3}}));
    crdt::doc b(2);
    ASSERT_FALSE(b.load(save_of(a)));
    ASSERT_EQ(dump_of(b), R"({"note":"two","other":3})");
    const std::size_t ops_before = b.op_count();
    const crdt::state_vector vec_before = vec_of(b);

    // Fork 1: a second doc with the same actor id writes a
    // different op 2 (same id, different payload) and chains
    // op 3' on it. Op 2' conflicts with the op 2 already in
    // the log, so the batch is rejected whole.
    crdt::doc c(1);
    ASSERT_FALSE(c.put({}, "note", crdt::value{"one"}));
    ASSERT_FALSE(c.put({}, "note", crdt::value{"forked"}));
    ASSERT_FALSE(c.put({}, "extra", crdt::value{std::int64_t{9}}));
    EXPECT_EQ(b.load(save_above(c, 1, 1)), kBadData);
    EXPECT_EQ(dump_of(b), R"({"note":"two","other":3})");
    EXPECT_EQ(b.op_count(), ops_before);
    EXPECT_EQ(vec_of(b), vec_before);

    // Fork 2: a different op 3' (different id payload, chained
    // on a different op 2') whose op 4' names lamport 3 as its
    // predecessor. The predecessor lamport matches the head,
    // but its hash does not: the stream already passed that
    // point with a different op.
    crdt::doc e(1);
    ASSERT_FALSE(e.put({}, "note", crdt::value{"one"}));
    ASSERT_FALSE(e.put({}, "x", crdt::value{std::int64_t{1}}));
    ASSERT_FALSE(e.put({}, "y", crdt::value{std::int64_t{2}}));
    ASSERT_FALSE(e.put({}, "z", crdt::value{std::int64_t{3}}));
    EXPECT_EQ(b.load(save_above(e, 1, 3)), kBadData);
    EXPECT_EQ(dump_of(b), R"({"note":"two","other":3})");
    EXPECT_EQ(b.op_count(), ops_before);
    EXPECT_EQ(vec_of(b), vec_before);

    // Fork 3 (the fuzzer's shape): an op whose lamport jumps
    // far past the head while naming an old predecessor. On
    // the unfixed code it applied and the watermark claimed
    // coverage of ops this replica never saw.
    crdt::doc g(1);
    ASSERT_FALSE(g.put({}, "note", crdt::value{"one"}));
    // Raise g's clock with a high-lamport op from another
    // actor, so g's next op lands at a huge lamport while
    // still chaining on its op 1. A doc cannot mint lamport
    // 2^56 through the API in reasonable time, so patch the
    // lamport bytes of actor 9's first op and re-seal its
    // record hash (FNV-1a 64 over the record before it).
    crdt::doc jumper(9);
    ASSERT_FALSE(jumper.put({}, "x", crdt::value{std::int64_t{1}}));
    std::vector<std::uint8_t> jumped = save_of(jumper);
    // Record layout: header 10, id (lamport at 10..17, actor
    // 18..25), prev lamport, prev hash, kind, parent, key,
    // payload, record hash (last 8 bytes).
    const std::uint64_t big = std::uint64_t{1} << 56;
    for (int i = 0; i < 8; ++i)
        jumped[10 + i] = static_cast<std::uint8_t>(big >> (8 * i));
    std::uint64_t hash = 14695981039346656037ULL;
    for (std::size_t i = 10; i < jumped.size() - 8; ++i) {
        hash ^= jumped[i];
        hash *= 1099511628211ULL;
    }
    for (int i = 0; i < 8; ++i)
        jumped[jumped.size() - 8 + i] =
            static_cast<std::uint8_t>(hash >> (8 * i));
    ASSERT_FALSE(g.load(jumped));
    ASSERT_FALSE(g.put({}, "note", crdt::value{"hell2"}));
    // g's note op now sits at lamport 2^56+1 chained on op 1.
    // Delivering it to b must not move b's watermark past the
    // honest ops 2 and 3. (The slice covers actor 9's jumped
    // op in the vector so only the forked actor-1 op is in
    // flight.)
    std::vector<std::uint8_t> fork3;
    ASSERT_FALSE(g.save_incremental({{1, {1, 0}}, {9, {big, 0}}},
                                    fork3));
    EXPECT_EQ(b.load(fork3), kBadData);
    EXPECT_EQ(dump_of(b), R"({"note":"two","other":3})");
    EXPECT_EQ(b.op_count(), ops_before);
    EXPECT_EQ(vec_of(b), vec_before);
}
