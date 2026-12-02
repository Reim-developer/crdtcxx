// 018_GroupedHuskRestore: a transaction group containing a
// restore of a husked node never became applicable, so the
// group stayed pending forever and sync wedged. A restore of a
// husk on a self-compacted doc was also silently lost.
//
// Bug: group validation resolves a member's dependencies
// against the state plus what earlier members create, but a
// restore that materializes a husk was not recorded as
// creating anything — so a member writing into the restored
// node validated not_found no matter the member order, and
// the group never applied. Separately, compact() recorded
// husk roots as pruned nodes, and every materialization path
// treats a pruned id as gone for good: on a self-compacted
// doc (a snapshot-loaded doc has an empty pruned set and
// worked) a restore of the husk no-opped and the node never
// came back.
//
// Fix: group validation seeds the overlay with the nodes the
// group's restores materialize (in any member order) and the
// apply pass defers a member whose dependency a later member
// materializes until it lands; compact() flags a husk root
// as a dropped husk instead of pruning it, so find_node
// hides the emptied shell while create_node can still bring
// it back — the same state a snapshot-loaded doc is in.
// Materialization by a creation op stays restricted to the
// husk's own holder (see bad_node_creation), so a smuggled
// creation op reusing a husk id at another holder is still
// rejected. A put that wins over a husk entry materializes
// the husked node as an orphan before replacing the entry —
// the state a doc that never compacted is in — so a later
// restore of it still finds its node (winning over the husk
// otherwise erased the only proof the node existed, and the
// restore pended forever). Relatedly, a node dropped
// without husk proof (an orphan dropped by compact) is
// absent from snapshot state with no trace; ops acting on
// it must no-op as pruned on a snapshot-loaded doc too, or
// they pend forever — pruned-ness is derived from the
// frontier (absent at or below it, no husk proof, not an
// element id), while creation ops still apply.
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
// map_put = 0, list_restore = 8, map_restore = 9, grouped
// marker = 7; payload tags: integer = 2, map = 5).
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

// A doc whose map m (1,6) was removed and compacted into a
// husk.
doc husked_map_doc() {
    doc s(6);
    EXPECT_FALSE(s.make_map({}, "m"));  // (1,6)
    EXPECT_FALSE(s.put({"m"}, "x", value(std::int64_t{1})));  // (2,6)
    EXPECT_FALSE(s.remove({"m"}));                            // (3,6)
    EXPECT_FALSE(s.compact({{6, {3, 0}}}));
    return s;
}

// Group: restore m at root (4,9), then put m.z=3 (5,9).
std::vector<std::uint8_t> restore_then_put_group() {
    auto b = hdr(2);
    grouped_head(b, 4, 9, 4, 2, 9);  // grouped map_restore
    oid(b, 0, 0);
    keyb(b, "m");
    oid(b, 1, 6);  // target: the husked map
    b.push_back(5);
    grouped_head(b, 5, 9, 4, 2, 0);  // grouped map_put
    oid(b, 1, 6);                    // parent: the husked map
    keyb(b, "z");
    tag_int(b, 3);
    return b;
}

// Group: put m.z=3 (4,9), then restore m at root (5,9). The
// write precedes the restore in lamport order.
std::vector<std::uint8_t> put_then_restore_group() {
    auto b = hdr(2);
    grouped_head(b, 4, 9, 4, 2, 0);  // grouped map_put
    oid(b, 1, 6);
    keyb(b, "z");
    tag_int(b, 3);
    grouped_head(b, 5, 9, 4, 2, 9);  // grouped map_restore
    oid(b, 0, 0);
    keyb(b, "m");
    oid(b, 1, 6);
    b.push_back(5);
    return b;
}

TEST(GroupedHuskRestore, RestoreThenPutOnSnapshotDoc) {
    doc s = husked_map_doc();
    doc t(7);
    ASSERT_FALSE(t.load_snapshot(snapshot_of(s)));
    ASSERT_FALSE(t.load(restore_then_put_group()));
    EXPECT_EQ(t.pending_count(), 0u);
    EXPECT_EQ(dump_of(t), "{\"m\":{\"x\":1,\"z\":3}}");
}

TEST(GroupedHuskRestore, PutThenRestoreOnSnapshotDoc) {
    doc s = husked_map_doc();
    doc t(7);
    ASSERT_FALSE(t.load_snapshot(snapshot_of(s)));
    ASSERT_FALSE(t.load(put_then_restore_group()));
    EXPECT_EQ(t.pending_count(), 0u);
    EXPECT_EQ(dump_of(t), "{\"m\":{\"x\":1,\"z\":3}}");
}

TEST(GroupedHuskRestore, RestoreThenPutOnSelfCompactedDoc) {
    doc t = husked_map_doc();
    ASSERT_FALSE(t.load(restore_then_put_group()));
    EXPECT_EQ(t.pending_count(), 0u);
    EXPECT_EQ(dump_of(t), "{\"m\":{\"x\":1,\"z\":3}}");
}

TEST(GroupedHuskRestore, PutThenRestoreOnSelfCompactedDoc) {
    doc t = husked_map_doc();
    ASSERT_FALSE(t.load(put_then_restore_group()));
    EXPECT_EQ(t.pending_count(), 0u);
    EXPECT_EQ(dump_of(t), "{\"m\":{\"x\":1,\"z\":3}}");
}

TEST(GroupedHuskRestore, UngroupedRestoreOnSelfCompactedDoc) {
    doc t = husked_map_doc();
    auto rs = hdr(1);
    op_head(rs, 4, 9, 9);  // map_restore
    oid(rs, 0, 0);
    keyb(rs, "m");
    oid(rs, 1, 6);
    rs.push_back(5);
    ASSERT_FALSE(t.load(rs));
    EXPECT_EQ(t.pending_count(), 0u);
    EXPECT_EQ(dump_of(t), "{\"m\":{\"x\":1}}");
    ASSERT_FALSE(t.put({"m"}, "y", value(std::int64_t{2})));
    EXPECT_EQ(dump_of(t), "{\"m\":{\"x\":1,\"y\":2}}");
}

TEST(GroupedHuskRestore, ScalarWinOverHuskThenRestore) {
    doc s = husked_map_doc();
    doc t(7);
    ASSERT_FALSE(t.load_snapshot(snapshot_of(s)));
    // A scalar put wins over the husk entry.
    auto put5 = hdr(1);
    op_head(put5, 4, 9, 0);  // map_put
    oid(put5, 0, 0);
    keyb(put5, "m");
    tag_int(put5, 5);
    ASSERT_FALSE(t.load(put5));
    ASSERT_EQ(dump_of(t), "{\"m\":5}");
    // A restore of the husked node out-ranks the scalar put and
    // brings the node back. (On the unfixed code the scalar win
    // erased the husk proof, and this restore pended forever.)
    auto rs = hdr(1);
    op_head(rs, 5, 9, 9);  // map_restore
    oid(rs, 0, 0);
    keyb(rs, "m");
    oid(rs, 1, 6);
    rs.push_back(5);
    ASSERT_FALSE(t.load(rs));
    EXPECT_EQ(t.pending_count(), 0u);
    EXPECT_EQ(dump_of(t), "{\"m\":{\"x\":1}}");
    ASSERT_FALSE(t.put({"m"}, "y", value(std::int64_t{2})));
    EXPECT_EQ(dump_of(t), "{\"m\":{\"x\":1,\"y\":2}}");
}

TEST(GroupedHuskRestore, ContainerWinOverHuskThenRestore) {
    doc t = husked_map_doc();
    // A new map wins over the husk entry.
    auto mk = hdr(1);
    op_head(mk, 4, 9, 0);  // map_put, creates node (4,9)
    oid(mk, 0, 0);
    keyb(mk, "m");
    mk.push_back(5);
    ASSERT_FALSE(t.load(mk));
    auto putz = hdr(1);
    op_head(putz, 5, 9, 0);
    oid(putz, 4, 9);
    keyb(putz, "z");
    tag_int(putz, 1);
    ASSERT_FALSE(t.load(putz));
    ASSERT_EQ(dump_of(t), "{\"m\":{\"z\":1}}");
    // Restoring the husked node out-ranks the new map.
    auto rs = hdr(1);
    op_head(rs, 6, 9, 9);
    oid(rs, 0, 0);
    keyb(rs, "m");
    oid(rs, 1, 6);
    rs.push_back(5);
    ASSERT_FALSE(t.load(rs));
    EXPECT_EQ(t.pending_count(), 0u);
    EXPECT_EQ(dump_of(t), "{\"m\":{\"x\":1}}");
}

TEST(GroupedHuskRestore, GroupedCreatorWithRehomedHusk) {
    // A transaction creates map m and puts m.x=1. The map is
    // removed, compacted into a husk at m, restored at b,
    // removed again, and compacted: the husk now sits at b,
    // while entry m still points at the dropped node.
    // Re-delivering the transaction must apply it
    // (materializing the node at its husk holder), not drop
    // it as malformed. Self-compacted throughout: on the
    // unfixed code the restore at b no-ops (the husk root
    // was pruned), the group is then dropped as malformed,
    // and the put pends forever.
    doc t(5);
    {
        auto tx = t.begin_transaction();
        ASSERT_FALSE(tx.make_map({}, "m"));  // (1,5)
        ASSERT_FALSE(tx.put({"m"}, "x", value(std::int64_t{1})));  // (2,5)
        ASSERT_FALSE(tx.commit());
    }
    ASSERT_FALSE(t.remove({"m"}));  // (3,5)
    ASSERT_FALSE(t.compact({{5, {3, 0}}}));
    auto rs_b = hdr(1);
    op_head(rs_b, 4, 9, 9);  // map_restore at b
    oid(rs_b, 0, 0);
    keyb(rs_b, "b");
    oid(rs_b, 1, 5);
    rs_b.push_back(5);
    ASSERT_FALSE(t.load(rs_b));
    auto rm_b = hdr(1);
    op_head(rm_b, 5, 9, 1);  // map_remove b
    oid(rm_b, 0, 0);
    keyb(rm_b, "b");
    ASSERT_FALSE(t.load(rm_b));
    ASSERT_FALSE(t.compact({{5, {3, 0}}, {9, {5, 0}}}));
    ASSERT_EQ(dump_of(t), "{}");
    // The original transaction arrives again, below the
    // frontier: the creator's effect is absent (the node is a
    // husk at b), so both members apply.
    auto g = hdr(2);
    grouped_head(g, 1, 5, 1, 2, 0);  // grouped map_put
    oid(g, 0, 0);
    keyb(g, "m");
    g.push_back(5);
    grouped_head(g, 2, 5, 1, 2, 0);  // grouped map_put
    oid(g, 1, 5);
    keyb(g, "x");
    tag_int(g, 1);
    ASSERT_FALSE(t.load(g));
    EXPECT_EQ(t.pending_count(), 0u);
    // Restoring at b shows the transaction's put landed, and
    // writes patch through b (the husk holder), not m.
    auto rs2 = hdr(1);
    op_head(rs2, 7, 9, 9);
    oid(rs2, 0, 0);
    keyb(rs2, "b");
    oid(rs2, 1, 5);
    rs2.push_back(5);
    ASSERT_FALSE(t.load(rs2));
    EXPECT_EQ(dump_of(t), "{\"b\":{\"x\":1}}");
}

// A node dropped as an orphan by compact() leaves no husk
// proof in the snapshot: the state simply does not hold it.
// An op acting on it no-ops on the compacting doc (the node
// is in its pruned set), but a snapshot-loaded doc has no
// pruned set — without deriving pruned-ness from the
// frontier (absent at or below it, no husk proof), the op
// pends forever waiting for a creation op every log has
// pruned, and snapshot-based sync can never drain it.
TEST(GroupedHuskRestore, PrunedAbsentNodeNoopsOnSnapshotDoc) {
    doc s(1);
    ASSERT_FALSE(s.put_counter({}, "n"));        // (1,1)
    ASSERT_FALSE(s.put({}, "n", value(5)));      // (2,1): counter orphaned
    ASSERT_FALSE(s.compact({{1, {2, 0}}}));           // (1,1) dropped, pruned
    std::vector<std::uint8_t> snap;
    ASSERT_FALSE(s.snapshot(snap));
    doc t(2);
    ASSERT_FALSE(t.load_snapshot(snap));
    ASSERT_EQ(dump_of(t), "{\"n\":5}");
    // counter_inc (3,9) into the pruned counter node.
    auto inc = hdr(1);
    op_head(inc, 3, 9, 4);
    oid(inc, 1, 1);
    u64(inc, 7);  // delta (i64)
    u64(inc, 7);  // total (i64)
    ASSERT_FALSE(t.load(inc));
    EXPECT_EQ(t.pending_count(), 0u);
    EXPECT_EQ(t.op_count(), 1u);
    EXPECT_EQ(dump_of(t), "{\"n\":5}");
    // The creation op arriving later still applies (it
    // carries the holder entry's LWW update; here it loses
    // to (2,1)), and nothing re-pends.
    auto create = hdr(1);
    op_head(create, 1, 1, 0);
    oid(create, 0, 0);
    keyb(create, "n");
    create.push_back(7);  // counter tag
    ASSERT_FALSE(t.load(create));
    EXPECT_EQ(t.pending_count(), 0u);
    EXPECT_EQ(dump_of(t), "{\"n\":5}");
}

TEST(GroupedHuskRestore, ListRestoreThenPutOnSnapshotDoc) {
    doc s(6);
    ASSERT_FALSE(s.make_list({}, "items"));        // (1,6)
    ASSERT_FALSE(s.make_map_at({"items"}, 0));     // (2,6)
    ASSERT_FALSE(s.remove({"items", std::size_t{0}}));  // (3,6)
    ASSERT_FALSE(s.compact({{6, {3, 0}}}));
    doc t(7);
    ASSERT_FALSE(t.load_snapshot(snapshot_of(s)));
    ASSERT_EQ(dump_of(t), "{\"items\":[]}");
    auto b = hdr(2);
    grouped_head(b, 4, 9, 4, 2, 8);  // grouped list_restore
    oid(b, 1, 6);                    // parent: the list
    oid(b, 2, 6);                    // target: the husked element
    b.push_back(5);                  // tag map
    grouped_head(b, 5, 9, 4, 2, 0);  // grouped map_put
    oid(b, 2, 6);                    // parent: the husked map
    keyb(b, "z");
    tag_int(b, 3);
    ASSERT_FALSE(t.load(b));
    EXPECT_EQ(t.pending_count(), 0u);
    EXPECT_EQ(dump_of(t), "{\"items\":[{\"z\":3}]}");
}

}  // namespace
