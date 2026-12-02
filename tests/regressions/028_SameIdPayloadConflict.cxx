// 028_SameIdPayloadConflict: two different ops sharing one
// id must be detected, not silently merged.
//
// Bug: deduplication keyed on the op id alone. An op whose
// payload bytes were altered (same id, different content)
// passed dedup wherever the honest op was not in the log to
// conflict with it — in a snapshot-loaded doc, or against a
// pending copy — and applied as a different op, so replicas
// with equal state vectors held different state. Found by
// the session fuzzer in CI on the v0.11.0 tag (same incident
// as 027).
//
// Fix: every op record carries a hash of its bytes, verified
// at decode, and ingest rejects a batch whose op id is
// already known — in the log, in the pending buffer, or at
// the pruned frontier's head — with a different hash.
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

std::vector<std::uint8_t> save_of(crdt::doc& d) {
    std::vector<std::uint8_t> out;
    EXPECT_FALSE(d.save(out));
    return out;
}

const std::error_code kBadData =
    crdt::make_error_code(crdt::errc::bad_data);

// Flip the last byte of the "hello" payload in a save and
// optionally re-seal the first record's hash. The first
// record starts at offset 10 and its hash sits right after
// the payload.
std::vector<std::uint8_t> flip_hello(std::vector<std::uint8_t> bytes,
                                     bool reseal) {
    const std::string needle = "hello";
    auto at = std::search(bytes.begin(), bytes.end(),
                          needle.begin(), needle.end());
    EXPECT_NE(at, bytes.end());
    at[4] = static_cast<std::uint8_t>('2');  // "hell2"
    if (reseal) {
        const std::size_t hash_at =
            static_cast<std::size_t>(at - bytes.begin()) + 5;
        std::uint64_t hash = 14695981039346656037ULL;
        for (std::size_t i = 10; i < hash_at; ++i) {
            hash ^= bytes[i];
            hash *= 1099511628211ULL;
        }
        for (int i = 0; i < 8; ++i)
            bytes[hash_at + i] =
                static_cast<std::uint8_t>(hash >> (8 * i));
    }
    return bytes;
}

}  // namespace

TEST(Regression028, SameIdDifferentPayloadIsRejected) {
    crdt::doc a(1);
    ASSERT_FALSE(a.put({}, "note", crdt::value{"hello"}));
    ASSERT_FALSE(a.put({}, "n", crdt::value{std::int64_t{1}}));
    const std::vector<std::uint8_t> honest = save_of(a);

    crdt::doc b(2);
    ASSERT_FALSE(b.load(honest));
    ASSERT_EQ(dump_of(b), R"({"n":1,"note":"hello"})");

    // Re-sealed forgery: the record hash verifies, so only
    // the identity conflict with the logged op can catch it.
    EXPECT_EQ(b.load(flip_hello(honest, true)), kBadData);
    EXPECT_EQ(dump_of(b), R"({"n":1,"note":"hello"})");
    EXPECT_EQ(b.op_count(), 2u);

    // Unsealed forgery: the record hash itself catches the
    // flipped byte at decode, before any op applies.
    crdt::doc c(3);
    EXPECT_EQ(c.load(flip_hello(honest, false)), kBadData);
    EXPECT_EQ(dump_of(c), "{}");
    EXPECT_EQ(c.op_count(), 0u);

    // Conflict against a pending copy: op 2 arrives first
    // and buffers behind its missing predecessor; a forged
    // op 2' (same id, different payload) must not replace it.
    crdt::doc d(4);
    std::vector<std::uint8_t> op2_only;
    ASSERT_FALSE(a.save_incremental({{1, {1, 0}}}, op2_only));
    ASSERT_FALSE(d.load(op2_only));
    ASSERT_EQ(d.pending_count(), 1u);

    crdt::doc e(1);
    ASSERT_FALSE(e.put({}, "note", crdt::value{"hello"}));
    ASSERT_FALSE(e.put({}, "n", crdt::value{std::int64_t{2}}));
    std::vector<std::uint8_t> forged_op2;
    ASSERT_FALSE(e.save_incremental({{1, {1, 0}}}, forged_op2));
    EXPECT_EQ(d.load(forged_op2), kBadData);
    EXPECT_EQ(d.pending_count(), 1u);
    EXPECT_EQ(dump_of(d), "{}");

    // The honest op 1 still completes the pending op 2.
    ASSERT_FALSE(d.load(honest));
    EXPECT_EQ(dump_of(d), R"({"n":1,"note":"hello"})");
    EXPECT_EQ(d.pending_count(), 0u);
}
