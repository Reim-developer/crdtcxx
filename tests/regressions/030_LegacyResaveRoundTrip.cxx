// 030_LegacyResaveRoundTrip: a doc built from a version 1
// log must survive its own save/load round-trip.
//
// Bug: version 1 ops carry no chain link. Re-saving them in
// the version 3 format wrote them as chained first ops
// (predecessor 0), so on reload the chain-head rule applied
// to them: a legacy op that had applied out of Lamport
// order — its dependency arrived after a higher-Lamport op
// of the same actor — was dropped as a fork, and the doc's
// own save failed to reload (bad_data, ops lost). Found by
// the decode fuzzer's save/reload invariant on a mutated
// version 1 input (fuzz/corpus/legacy_resave_crash.hex).
//
// Fix: the version 3 record writes an all-ones predecessor
// Lamport for a re-saved legacy op, marking it unchained;
// it applies in dependency order on reload, exactly as it
// did from the version 1 bytes.
#include "crdtcxx/crdtcxx.hxx"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <vector>

namespace {

void u16(std::vector<std::uint8_t>& b, std::uint16_t v) {
    b.push_back(static_cast<std::uint8_t>(v & 0xFF));
    b.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
}

void u32(std::vector<std::uint8_t>& b, std::uint32_t v) {
    for (int i = 0; i < 4; ++i)
        b.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF));
}

void u64(std::vector<std::uint8_t>& b, std::uint64_t v) {
    for (int i = 0; i < 8; ++i)
        b.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF));
}

void oid(std::vector<std::uint8_t>& b, std::uint64_t lamport,
         std::uint64_t actor) {
    u64(b, lamport);
    u64(b, actor);
}

void key_bytes(std::vector<std::uint8_t>& b, const std::string& s) {
    u32(b, static_cast<std::uint32_t>(s.size()));
    b.insert(b.end(), s.begin(), s.end());
}

std::string dump_of(crdt::doc& d) {
    std::string out;
    EXPECT_FALSE(d.dump(out));
    return out;
}

}  // namespace

TEST(Regression030, LegacyLogResavesAndReloads) {
    // A version 1 log where op (3,1) writes into the map node
    // op (100,1) creates: the write's Lamport is below its
    // dependency's, so it applies only on retry, after the
    // higher-Lamport creator. (An honest stream cannot mint
    // this shape — a writer's clock passes the creator's
    // Lamport first — but mutated legacy bytes can, and the
    // round-trip invariant must hold for them too.) Wire
    // kind map_put is 0; payload tags: integer 2, map 5.
    std::vector<std::uint8_t> log{'C', 'R', 'D', 'T'};
    u16(log, 1);
    u32(log, 2);
    // (3,1) put x=1 into node (100,1).
    oid(log, 3, 1);
    log.push_back(0);
    oid(log, 100, 1);
    key_bytes(log, "x");
    log.push_back(2);
    u64(log, 1);
    // (100,1) make_map "m" at the root (creates node (100,1)).
    oid(log, 100, 1);
    log.push_back(0);
    oid(log, 0, 0);
    key_bytes(log, "m");
    log.push_back(5);

    crdt::doc d(9);
    ASSERT_FALSE(d.load(log));
    EXPECT_EQ(d.op_count(), 2u);
    EXPECT_EQ(d.pending_count(), 0u);
    EXPECT_EQ(dump_of(d), R"({"m":{"x":1}})");

    // The doc's own save reloads cleanly and reproduces it.
    std::vector<std::uint8_t> saved;
    ASSERT_FALSE(d.save(saved));
    crdt::doc e(10);
    ASSERT_FALSE(e.load(saved));
    EXPECT_EQ(e.op_count(), 2u);
    EXPECT_EQ(e.pending_count(), 0u);
    EXPECT_EQ(dump_of(e), dump_of(d));

    // And loading the same bytes again is a no-op.
    ASSERT_FALSE(e.load(saved));
    EXPECT_EQ(e.op_count(), 2u);
    EXPECT_EQ(dump_of(e), dump_of(d));
}
