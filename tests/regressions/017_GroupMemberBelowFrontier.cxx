// 017_GroupMemberBelowFrontier: a below-frontier transaction
// member whose effect was already in the state was applied and
// recorded again when its group completed.
//
// Bug: the below-frontier duplicate filter ignored an op whose
// effect was already present (014), but a group member bypassed
// that check — membership in a held group counted as "needed"
// unconditionally. When the group completed, the member applied
// a second time. For a creation op that is not a no-op: apply
// re-links the node's holder before the LWW check, so
// re-applying a creator whose node a later restore had re-homed
// rewired the holder back to the creator's key. Dumps still
// converged (they render through the holder entry), but the
// node's patches resolved to the wrong path, and the member was
// recorded a second time, forking the log from replicas that
// saw it pre-frontier.
//
// Fix: a below-frontier group member whose effect is already in
// the state is counted satisfied — it completes the group
// without applying or recording. The effect check is per kind
// (a creator counts when its node is present with the created
// kind or pruned; other kinds read their LWW/slot metadata), a
// husk never counts (the member must apply to materialize it),
// and the check runs again when the group applies, because a
// member buffered while its effect was absent can have its
// effect materialized by a sibling restore before the group
// completes.
// Fix commit: 578ff7c
#include "crdtcxx/crdtcxx.hxx"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <vector>

namespace {

using namespace crdt;

std::string dump_of(doc& d) {
    std::string out;
    EXPECT_FALSE(d.dump(out));
    return out;
}

// Byte helpers for the hand-built op logs below (wire bytes:
// map_put = 0, counter_inc = 4, map_restore = 9, grouped marker
// = 7; payload tags: integer = 2, map = 5).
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
void oid(std::vector<std::uint8_t>& b, std::uint64_t l, std::uint64_t a) {
    u64(b, l);
    u64(b, a);
}
void keyb(std::vector<std::uint8_t>& b, const std::string& s) {
    u32(b, static_cast<std::uint32_t>(s.size()));
    b.insert(b.end(), s.begin(), s.end());
}
std::vector<std::uint8_t> hdr(std::uint32_t count) {
    std::vector<std::uint8_t> b{'C', 'R', 'D', 'T'};
    u16(b, 1);
    u32(b, count);
    return b;
}
void op_head(std::vector<std::uint8_t>& b, std::uint64_t l, std::uint64_t a,
             std::uint8_t kind) {
    oid(b, l, a);
    b.push_back(kind);
}
void grouped_head(std::vector<std::uint8_t>& b, std::uint64_t l,
                  std::uint64_t a, std::uint64_t gl, std::uint32_t gs,
                  std::uint8_t kind) {
    oid(b, l, a);
    b.push_back(7);  // grouped marker
    u64(b, gl);
    u32(b, gs);
    b.push_back(kind);
}
void tag_int(std::vector<std::uint8_t>& b, std::int64_t v) {
    b.push_back(2);
    u64(b, static_cast<std::uint64_t>(v));
}

std::vector<std::uint8_t> snapshot_of(doc& d) {
    std::vector<std::uint8_t> snap;
    EXPECT_FALSE(d.snapshot(snap));
    return snap;
}

bool has_target(const std::vector<patch>& patches, patch_kind kind,
                const path& target) {
    for (const patch& p : patches) {
        if (p.kind != kind || p.target.size() != target.size()) continue;
        bool same = true;
        for (std::size_t i = 0; i < target.size(); ++i) {
            if (p.target[i].is_index != target[i].is_index ||
                (!target[i].is_index && p.target[i].key != target[i].key))
                same = false;
        }
        if (same) return true;
    }
    return false;
}

TEST(GroupMemberBelowFrontier, SatisfiedMemberDoesNotReapply) {
    // S: counter c (1,5); a transaction {make_map a (2,5),
    // increment c by 5 (3,5)}; put a.x=1 (4,5); remove a (5,5).
    // Compacted past everything: a is a husk, c is 5.
    doc s(5);
    ASSERT_FALSE(s.put_counter({}, "c"));
    {
        auto tx = s.begin_transaction();
        ASSERT_FALSE(tx.make_map({}, "a"));
        ASSERT_FALSE(tx.increment({"c"}, 5));
        ASSERT_FALSE(tx.commit());
    }
    ASSERT_FALSE(s.put({"a"}, "x", value(std::int64_t{1})));
    ASSERT_FALSE(s.remove({"a"}));
    ASSERT_FALSE(s.compact({{5, {5, 0}}}));

    doc t(6);
    ASSERT_FALSE(t.load_snapshot(snapshot_of(s)));
    ASSERT_EQ(dump_of(t), "{\"c\":counter(5)}");

    // A put into the husked node applies to its retained
     // interior, invisible until a restore.
    auto put_y = hdr(1);
    op_head(put_y, 6, 9, 0);  // map_put
    oid(put_y, 2, 5);         // parent: the husked map
    keyb(put_y, "y");
    tag_int(put_y, 2);
    ASSERT_FALSE(t.load(put_y));
    ASSERT_EQ(t.pending_count(), 0u);

    // The transaction's make_map member arrives below the
    // frontier. The husk means its effect is absent, so it is
    // buffered for its group.
    auto g_make = hdr(1);
    grouped_head(g_make, 2, 5, 2, 2, 0);  // grouped map_put
    oid(g_make, 0, 0);                    // parent: root
    keyb(g_make, "a");
    g_make.push_back(5);  // tag map
    ASSERT_FALSE(t.load(g_make));
    ASSERT_EQ(t.pending_count(), 1u);

    // A restore materializes the husk at a, revealing the
    // put. The group member stays buffered (its group is
    // incomplete).
    auto rs_a = hdr(1);
    op_head(rs_a, 7, 9, 9);  // map_restore
    oid(rs_a, 0, 0);
    keyb(rs_a, "a");
    oid(rs_a, 2, 5);
    rs_a.push_back(5);
    ASSERT_FALSE(t.load(rs_a));
    ASSERT_EQ(dump_of(t), "{\"a\":{\"x\":1,\"y\":2},\"c\":counter(5)}");
    ASSERT_EQ(t.pending_count(), 1u);

    // a is overwritten with a scalar, then the node is re-homed
    // to b by a second restore.
    auto put9 = hdr(1);
    op_head(put9, 8, 9, 0);
    oid(put9, 0, 0);
    keyb(put9, "a");
    tag_int(put9, 9);
    ASSERT_FALSE(t.load(put9));
    auto rs_b = hdr(1);
    op_head(rs_b, 9, 9, 9);
    oid(rs_b, 0, 0);
    keyb(rs_b, "b");
    oid(rs_b, 2, 5);
    rs_b.push_back(5);
    ASSERT_FALSE(t.load(rs_b));
    ASSERT_EQ(dump_of(t), "{\"a\":9,\"b\":{\"x\":1,\"y\":2},\"c\":counter(5)}");

    // The transaction's counter member arrives and completes
    // the group. Both members' effects are already in the
    // state (the node is materialized, the counter slot is at
    // lamport 3), so both count satisfied: nothing applies,
    // nothing records.
    auto g_inc = hdr(1);
    grouped_head(g_inc, 3, 5, 2, 2, 4);  // grouped counter_inc
    oid(g_inc, 1, 5);                    // target: the counter
    u64(g_inc, 5);                       // delta
    u64(g_inc, 5);                       // total
    ASSERT_FALSE(t.load(g_inc));
    EXPECT_EQ(t.pending_count(), 0u);
    EXPECT_EQ(t.op_count(), 4u);  // put_y, both restores, put9
    EXPECT_EQ(dump_of(t), "{\"a\":9,\"b\":{\"x\":1,\"y\":2},\"c\":counter(5)}");

    // The node's holder still points at b: a write into it
    // patches /b/z, not /a/z. (On the unfixed code the group
    // completion re-applied make_map, rewiring the holder to
    // a, and this patch read /a/z.)
    std::vector<patch> patches;
    ASSERT_FALSE(t.take_patches(patches));
    ASSERT_FALSE(t.put({"b"}, "z", value(std::int64_t{3})));
    ASSERT_FALSE(t.take_patches(patches));
    EXPECT_EQ(patches.size(), 1u);
    EXPECT_TRUE(has_target(patches, patch_kind::put, {"b", "z"}));
}

TEST(GroupMemberBelowFrontier, UngroupedCreatorBelowFrontierApplies) {
    // The same effect check guards ungrouped ops: a creation
    // op whose node is absent must apply even when no pending
    // op references it yet, because it also carries its holder
    // entry's LWW update. Skipping it left the entry winner
    // behind the one replicas that applied it computed. The
    // ops below are chained (wire version 2), so the creator
    // is delivered out of order: its successor pends on it,
    // the creator applies and wins the entry, and a later
    // re-delivery below the compacted frontier is the
    // duplicate the effect check skips.
    doc s(5);
    ASSERT_FALSE(s.make_map({}, "m"));  // (1,5)
    ASSERT_FALSE(s.remove({"m"}));      // (2,5)
    ASSERT_FALSE(s.compact({{5, {2, 0}}}));
    doc t(6);
    ASSERT_FALSE(t.load_snapshot(snapshot_of(s)));
    const auto hdr2 = [](std::uint32_t count) {
        std::vector<std::uint8_t> b{'C', 'R', 'D', 'T'};
        u16(b, 2);
        u32(b, count);
        return b;
    };
    const auto op_head2 = [](std::vector<std::uint8_t>& b, std::uint64_t l,
                             std::uint64_t a, std::uint64_t prev,
                             std::uint8_t kind) {
        oid(b, l, a);
        u64(b, prev);
        b.push_back(kind);
    };
    // Restore the husked map: entry m holds node (1,5).
    auto rs = hdr2(1);
    op_head2(rs, 4, 9, 0, 9);  // map_restore
    oid(rs, 0, 0);
    keyb(rs, "m");
    oid(rs, 1, 5);
    rs.push_back(5);
    ASSERT_FALSE(t.load(rs));
    ASSERT_EQ(dump_of(t), "{\"m\":{}}");
    // (7,9) chains on (5,9), which t has not seen: it pends.
    auto putz = hdr2(1);
    op_head2(putz, 7, 9, 5, 0);
    oid(putz, 0, 0);
    keyb(putz, "z");
    tag_int(putz, 1);
    ASSERT_FALSE(t.load(putz));
    EXPECT_EQ(t.pending_count(), 1u);
    // (5,9) creates a new map at m: it applies, wins the entry
    // over the restore, and releases (7,9).
    auto mk = hdr2(1);
    op_head2(mk, 5, 9, 4, 0);  // map_put
    oid(mk, 0, 0);
    keyb(mk, "m");
    mk.push_back(5);
    ASSERT_FALSE(t.load(mk));
    EXPECT_EQ(t.pending_count(), 0u);
    EXPECT_EQ(dump_of(t), "{\"m\":{},\"z\":1}");
    // Compact past (5,9), then re-deliver it: below the
    // frontier with its effect present, it is a duplicate —
    // skipped, not recorded again.
    ASSERT_FALSE(t.compact({{5, {2, 0}}, {9, {7, 0}}}));
    const std::size_t ops_before = t.op_count();
    ASSERT_FALSE(t.load(mk));
    EXPECT_EQ(t.op_count(), ops_before);
    // A put into the new map lands (on the unfixed code the
    // creator was skipped and this put pended forever).
    auto putx = hdr2(1);
    op_head2(putx, 8, 9, 7, 0);
    oid(putx, 5, 9);  // parent: the new map
    keyb(putx, "x");
    tag_int(putx, 1);
    ASSERT_FALSE(t.load(putx));
    EXPECT_EQ(t.pending_count(), 0u);
    EXPECT_EQ(dump_of(t), "{\"m\":{\"x\":1},\"z\":1}");
}

}  // namespace
