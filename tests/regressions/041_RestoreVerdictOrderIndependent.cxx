// 041_RestoreVerdictOrderIndependent: a map_restore whose
// child is still held by another entry must buffer, not
// drop, and a husk naming a different node must not decide
// the verdict.
//
// Bug: map_restore validation returned invalid_argument
// when the child node was still pointed at by its old
// holder entry. Whether the displacing put had applied yet
// is delivery order, so one peer dropped the restore while
// another applied it — permanent divergence from the same
// op set (found by the decode fuzzer: a saved stream
// reloaded in id order dropped a restore the original
// stream order had applied). The husk branch had the same
// flaw through local compact() state: a husk naming a
// different node rejected a restore that peers without
// compaction applied.
//
// Fix: "still held elsewhere" and "strict holder ancestor"
// verdicts are not_found (buffer and retry); only restoring
// a node into itself or restoring the root is permanently
// invalid. A husk for a different node falls through to the
// general checks.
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

void u32(std::vector<std::uint8_t>& b, std::uint32_t v) {
    for (int i = 0; i < 4; ++i)
        b.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF));
}

void u64(std::vector<std::uint8_t>& b, std::uint64_t v) {
    for (int i = 0; i < 8; ++i)
        b.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF));
}

void oid(std::vector<std::uint8_t>& b, std::uint64_t l, std::uint64_t a) {
    u64(b, l);
    u64(b, a);
}

void keyb(std::vector<std::uint8_t>& b, const char* k) {
    u32(b, static_cast<std::uint32_t>(std::string(k).size()));
    while (*k != '\0') b.push_back(static_cast<std::uint8_t>(*k++));
}

std::vector<std::uint8_t> hdr2(std::uint32_t count) {
    std::vector<std::uint8_t> b{'C', 'R', 'D', 'T', 2, 0};
    u32(b, count);
    return b;
}

void op_head2(std::vector<std::uint8_t>& b, std::uint64_t l,
              std::uint64_t a, std::uint64_t prev, std::uint8_t kind) {
    oid(b, l, a);
    u64(b, prev);
    b.push_back(kind);
}

// (1,9) map_put root "m" = map: creates node (1,9) at m.
std::vector<std::uint8_t> create_a() {
    auto b = hdr2(1);
    op_head2(b, 1, 9, 0, 0);
    oid(b, 0, 0);
    keyb(b, "m");
    b.push_back(5);  // map tag
    return b;
}

// (2,9) map_put root "m" = map: creates (2,9), displacing
// (1,9) from the entry.
std::vector<std::uint8_t> displace() {
    auto b = hdr2(1);
    op_head2(b, 2, 9, 1, 0);
    oid(b, 0, 0);
    keyb(b, "m");
    b.push_back(5);
    return b;
}

// (1,10) map_restore root "r" target (1,9): re-homes the
// displaced map under r. A different actor, so the op's
// chain position never masks the holder verdict behind a
// chain-pending wait.
std::vector<std::uint8_t> restore_a() {
    auto b = hdr2(1);
    op_head2(b, 1, 10, 0, 9);
    oid(b, 0, 0);
    keyb(b, "r");
    oid(b, 1, 9);
    b.push_back(5);
    return b;
}

}  // namespace

TEST(Regression041, RestoreBuffersUntilDisplacerArrives) {
    // Displacer first: the restore applies at once.
    crdt::doc p(1);
    ASSERT_FALSE(p.load(create_a()));
    ASSERT_FALSE(p.load(displace()));
    ASSERT_FALSE(p.load(restore_a()));
    EXPECT_EQ(dump_of(p), R"({"m":{},"r":{}})");
    EXPECT_EQ(p.pending_count(), 0u);

    // Restore first: node (1,9) is still held at m, so the
    // restore buffers (load succeeds, one pending) and
    // applies when the displacer lands. On the unfixed code
    // the restore was dropped as malformed and the load
    // reported bad_data.
    crdt::doc q(2);
    ASSERT_FALSE(q.load(create_a()));
    ASSERT_FALSE(q.load(restore_a()));
    EXPECT_EQ(q.pending_count(), 1u);
    EXPECT_EQ(dump_of(q), R"({"m":{}})");
    ASSERT_FALSE(q.load(displace()));
    EXPECT_EQ(q.pending_count(), 0u);
    EXPECT_EQ(dump_of(q), dump_of(p));
}

TEST(Regression041, SavedStreamReloadMatchesOriginalOrder) {
    // The fuzzer's shape: a doc built in one delivery order
    // saves a stream that reloads in id order; the reload
    // must reproduce the doc exactly.
    crdt::doc p(1);
    ASSERT_FALSE(p.load(create_a()));
    ASSERT_FALSE(p.load(restore_a()));
    ASSERT_FALSE(p.load(displace()));
    std::vector<std::uint8_t> saved;
    ASSERT_FALSE(p.save(saved));
    crdt::doc r(2);
    ASSERT_FALSE(r.load(saved));
    EXPECT_EQ(dump_of(r), dump_of(p));
    EXPECT_EQ(r.pending_count(), 0u);
}
