// 029_SnapshotByteFlip: a corrupted snapshot must be
// rejected, not loaded as different state.
//
// Bug: snapshots carried no integrity check. A flipped byte
// in a snapshot — a payload character, a lamport, a holder
// link — decoded as a valid but different document, and
// because the frontier vector still matched the sender's,
// replicas reported convergence on different state. Found
// while hardening the session fuzzer's snapshot path after
// the v0.11.0 CI failure (see 027).
//
// Fix: snapshot format version 6 appends a hash of every
// preceding byte, verified before parsing; the frontier
// entries also carry each actor's chain-head hash, so a
// snapshot cannot silently re-anchor a chain.
#include "crdtcxx/crdtcxx.hxx"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace {

std::string dump_of(crdt::doc& d) {
    std::string out;
    EXPECT_FALSE(d.dump(out));
    return out;
}

const std::error_code kBadData =
    crdt::make_error_code(crdt::errc::bad_data);

}  // namespace

TEST(Regression029, FlippedSnapshotBytesAreRejected) {
    crdt::doc a(1);
    ASSERT_FALSE(a.put({}, "note", crdt::value{"hello"}));
    ASSERT_FALSE(a.make_list({}, "items"));
    ASSERT_FALSE(a.insert({crdt::path_segment::key_of("items")}, 0,
                          crdt::value{std::int64_t{7}}));
    ASSERT_FALSE(a.put_counter({}, "views"));
    ASSERT_FALSE(a.increment({crdt::path_segment::key_of("views")}, 3));
    std::vector<std::uint8_t> snap;
    ASSERT_FALSE(a.snapshot(snap));
    ASSERT_GT(snap.size(), 32u);

    // The honest snapshot loads and reproduces the state.
    crdt::doc ok(2);
    ASSERT_FALSE(ok.load_snapshot(snap));
    EXPECT_EQ(dump_of(ok), dump_of(a));

    // A flipped payload byte: "hello" becomes "hell2".
    {
        std::vector<std::uint8_t> forged = snap;
        const std::string needle = "hello";
        auto at = std::search(forged.begin(), forged.end(),
                              needle.begin(), needle.end());
        ASSERT_NE(at, forged.end());
        at[4] = static_cast<std::uint8_t>('2');
        crdt::doc b(3);
        EXPECT_EQ(b.load_snapshot(forged), kBadData);
        EXPECT_EQ(dump_of(b), "{}");
        EXPECT_EQ(b.op_count(), 0u);
    }

    // A flipped byte in the middle of the snapshot (some
    // structural field) is caught the same way.
    {
        std::vector<std::uint8_t> forged = snap;
        forged[forged.size() / 2] ^= 0xFF;
        crdt::doc b(4);
        EXPECT_EQ(b.load_snapshot(forged), kBadData);
        EXPECT_EQ(dump_of(b), "{}");
    }

    // A flipped byte in the trailing hash itself.
    {
        std::vector<std::uint8_t> forged = snap;
        forged.back() ^= 0xFF;
        crdt::doc b(5);
        EXPECT_EQ(b.load_snapshot(forged), kBadData);
        EXPECT_EQ(dump_of(b), "{}");
    }
}
