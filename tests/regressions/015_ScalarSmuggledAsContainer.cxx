// 015_ScalarSmuggledAsContainer: 014's husk materialization treated
// any childless element or entry as a husk, so a crafted
// below-frontier op reusing a live scalar's creating-op id attached
// a child node to the scalar and the value was lost (an int became a
// map, a null became a list that accepted inserts). A scalar-tag
// check cannot close it: a null value's payload is identical to a
// husk's. The same hole existed in list_restore (a container tag on
// a tombstoned scalar whose value compact() had freed) and in
// map_restore (a container tag on a removed null-valued entry —
// which satisfies every value check for a husk without ever having
// held a node, and accepted any target id, even one that never
// existed).
//
// Fix commit: 5554b6d (husks are marked explicitly where they are
// created — compact's drop of a tombstoned subtree, round-tripped
// through snapshot format v3 — and only a marked husk may
// materialize a node, with its recorded kind and, for a map entry,
// its recorded node id).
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

path keys(std::initializer_list<const char*> ks) {
    path p;
    for (const char* k : ks) p.push_back(path_segment::key_of(k));
    return p;
}

// Byte helpers for the hand-built op logs below (wire bytes:
// list_insert = 2, list_restore = 8, map_restore = 9; payload
// tags: map = 5, list = 6).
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
void tag_int(std::vector<std::uint8_t>& b, std::int64_t v) {
    b.push_back(2);
    u64(b, static_cast<std::uint64_t>(v));
}

std::vector<std::uint8_t> snapshot_of(doc& d) {
    std::vector<std::uint8_t> snap;
    EXPECT_FALSE(d.snapshot(snap));
    return snap;
}

// Doc A: list "items" = [42, null] (ops (1,1) make_list, (2,1)
// insert int, (3,1) insert null). Doc B loads the snapshot.
doc make_victim_doc(std::vector<std::uint8_t>& snap_out) {
    doc a(1);
    EXPECT_FALSE(a.make_list({}, "items"));
    EXPECT_FALSE(a.insert(keys({"items"}), 0, value(42)));
    EXPECT_FALSE(a.insert(keys({"items"}), 1, value(nullptr)));
    snap_out = snapshot_of(a);
    doc b(2);
    EXPECT_FALSE(b.load_snapshot(snap_out));
    return b;
}

// X: map_put id (x_lamport,1) with parent = the victim element id
// (not a node, so X pends as not_found and references the victim
// id). Y: list_insert with the victim's own creating-op id and a
// container tag, below the frontier — the smuggled op.
std::vector<std::uint8_t> smuggled_log(std::uint64_t x_lamport,
                                       std::uint64_t victim_lamport,
                                       std::uint64_t after_lamport,
                                       std::uint64_t after_actor,
                                       std::uint8_t tag) {
    auto log = hdr(2);
    op_head(log, x_lamport, 1, 0);  // map_put
    oid(log, victim_lamport, 1);    // parent: the victim element
    keyb(log, "k");
    tag_int(log, 7);
    op_head(log, victim_lamport, 1, 2);  // list_insert
    oid(log, 1, 1);                      // parent: the list node
    oid(log, after_lamport, after_actor);
    log.push_back(tag);  // container tag, no payload
    return log;
}

TEST(HuskScalarSmuggle, IntElementStaysInt) {
    std::vector<std::uint8_t> snap;
    doc b = make_victim_doc(snap);
    ASSERT_EQ(dump_of(b), "{\"items\":[42,null]}");
    // The smuggled op is malformed, so load reports bad_data; the
    // pending op X stays buffered and the state is untouched.
    EXPECT_EQ(b.load(smuggled_log(4, 2, 0, 0, 5)),
              make_error_code(errc::bad_data));  // tag map
    // On the unfixed code the dump became {"items":[{"k":7},null]}:
    // the int 42 was replaced by a map holding X's put.
    EXPECT_EQ(dump_of(b), "{\"items\":[42,null]}");
    EXPECT_EQ(b.op_count(), 0u);  // Y dropped, X still pending
    EXPECT_EQ(b.pending_count(), 1u);
    // A peer without the crafted log converges.
    doc c(3);
    ASSERT_FALSE(c.load_snapshot(snap));
    EXPECT_EQ(dump_of(c), dump_of(b));
    // The doc stays usable.
    ASSERT_FALSE(b.insert(keys({"items"}), 2, value(std::int64_t{9})));
    EXPECT_EQ(dump_of(b), "{\"items\":[42,null,9]}");
}

TEST(HuskScalarSmuggle, NullElementStaysNull) {
    std::vector<std::uint8_t> snap;
    doc b = make_victim_doc(snap);
    ASSERT_EQ(dump_of(b), "{\"items\":[42,null]}");
    EXPECT_EQ(b.load(smuggled_log(5, 3, 2, 1, 6)),
              make_error_code(errc::bad_data));  // tag list
    // On the unfixed code the dump became {"items":[42,[]]} and an
    // insert into the smuggled list gave {"items":[42,[9]]}.
    EXPECT_EQ(dump_of(b), "{\"items\":[42,null]}");
    EXPECT_EQ(b.op_count(), 0u);
    // The smuggled op reuses the frontier head's id with
    // different content, so the batch is rejected whole and
    // the pending op X is not buffered either.
    EXPECT_EQ(b.pending_count(), 0u);
    // The null is still a scalar, not a container: inserting into
    // it fails instead of writing into a smuggled list.
    EXPECT_TRUE(b.insert({path_segment::key_of("items"),
                          path_segment::index_of(1)},
                         0, value(9)));
    EXPECT_EQ(dump_of(b), "{\"items\":[42,null]}");
    doc c(3);
    ASSERT_FALSE(c.load_snapshot(snap));
    EXPECT_EQ(dump_of(c), dump_of(b));
}

TEST(HuskScalarSmuggle, ListRestoreOnFreedScalarIsDropped) {
    doc a(1);
    ASSERT_FALSE(a.make_list({}, "items"));
    ASSERT_FALSE(a.insert(keys({"items"}), 0, value(42)));  // (2,1)
    ASSERT_FALSE(a.remove({path_segment::key_of("items"),
                           path_segment::index_of(0)}));  // (3,1)
    ASSERT_FALSE(a.compact({{1, {3, 0}}}));  // frees the scalar
    doc b(2);
    ASSERT_FALSE(b.load_snapshot(snapshot_of(a)));
    ASSERT_EQ(dump_of(b), "{\"items\":[]}");
    // A restore carrying a map tag for the tombstoned scalar.
    auto log = hdr(1);
    op_head(log, 4, 1, 8);  // list_restore
    oid(log, 1, 1);         // parent: the list
    oid(log, 2, 1);         // target: the scalar element
    log.push_back(5);       // tag map
    EXPECT_EQ(b.load(log), make_error_code(errc::bad_data));
    // On the unfixed code the dump became {"items":[{}]} and a put
    // into it gave {"items":[{"x":7}]}.
    EXPECT_EQ(dump_of(b), "{\"items\":[]}");
    EXPECT_EQ(b.op_count(), 0u);
    EXPECT_TRUE(b.put({path_segment::key_of("items"),
                       path_segment::index_of(0)},
                      "x", value(7)));
}

TEST(HuskScalarSmuggle, MapRestoreOnRemovedNullIsDropped) {
    doc b(1);
    ASSERT_FALSE(b.put({}, "a", value(nullptr)));  // (1,1)
    ASSERT_FALSE(b.remove(keys({"a"})));            // (2,1)
    ASSERT_EQ(dump_of(b), "{}");
    // A restore carrying a map tag for the removed null entry,
    // naming the null put's own id as the target.
    auto log = hdr(1);
    op_head(log, 3, 1, 9);  // map_restore
    oid(log, 0, 0);         // parent: root
    keyb(log, "a");
    oid(log, 1, 1);  // target: the null put's id
    log.push_back(5);  // tag map
    ASSERT_FALSE(b.load(log));
    // On the unfixed code the dump became {"a":{}}.
    EXPECT_EQ(dump_of(b), "{}");
    EXPECT_EQ(b.op_count(), 2u);  // put + remove only
    EXPECT_EQ(b.pending_count(), 1u);  // restore pends: no such node
    // The same shape with a target id that never existed at all.
    doc c(1);
    ASSERT_FALSE(c.put({}, "a", value(nullptr)));
    ASSERT_FALSE(c.remove(keys({"a"})));
    auto log2 = hdr(1);
    op_head(log2, 3, 1, 9);  // map_restore
    oid(log2, 0, 0);
    keyb(log2, "a");
    oid(log2, 99, 1);  // target: never existed
    log2.push_back(6);  // tag list
    ASSERT_FALSE(c.load(log2));
    EXPECT_EQ(dump_of(c), "{}");
    EXPECT_EQ(c.op_count(), 2u);
    // Both docs stay usable.
    ASSERT_FALSE(b.put({}, "b", value(std::int64_t{1})));
    EXPECT_EQ(dump_of(b), "{\"b\":1}");
    ASSERT_FALSE(c.put({}, "b", value(std::int64_t{1})));
    EXPECT_EQ(dump_of(c), "{\"b\":1}");
}

TEST(HuskScalarSmuggle, LegitHuskMaterializationStillWorks) {
    // The fix must not over-block: a real husk still materializes.
    // List side: a map element, removed, compacted, snapshotted.
    doc s(5);
    ASSERT_FALSE(s.make_list({}, "items"));
    ASSERT_FALSE(s.make_map_at(keys({"items"}), 0));  // (2,5)
    ASSERT_FALSE(s.remove({path_segment::key_of("items"),
                           path_segment::index_of(0)}));  // (3,5)
    ASSERT_FALSE(s.compact({{5, {3, 0}}}));
    doc t(6);
    ASSERT_FALSE(t.load_snapshot(snapshot_of(s)));
    auto rs = hdr(1);
    op_head(rs, 5, 9, 8);  // list_restore
    oid(rs, 1, 5);         // parent: the list
    oid(rs, 2, 5);         // target: the husked element
    rs.push_back(5);       // tag map
    ASSERT_FALSE(t.load(rs));
    EXPECT_EQ(dump_of(t), "{\"items\":[{}]}");
    ASSERT_FALSE(t.put({path_segment::key_of("items"),
                        path_segment::index_of(0)},
                       "y", value(std::int64_t{2})));
    EXPECT_EQ(dump_of(t), "{\"items\":[{\"y\":2}]}");
    // Map side: a map entry, removed, compacted, snapshotted; the
    // restore must name the husked node's id.
    doc s2(5);
    ASSERT_FALSE(s2.make_map({}, "a"));  // (1,5)
    ASSERT_FALSE(s2.put(keys({"a"}), "x", value(std::int64_t{1})));
    ASSERT_FALSE(s2.remove(keys({"a"})));  // (3,5)
    ASSERT_FALSE(s2.compact({{5, {3, 0}}}));
    doc t2(6);
    ASSERT_FALSE(t2.load_snapshot(snapshot_of(s2)));
    auto rs2 = hdr(1);
    op_head(rs2, 5, 9, 9);  // map_restore
    oid(rs2, 0, 0);         // parent: root
    keyb(rs2, "a");
    oid(rs2, 1, 5);  // target: the husked map
    rs2.push_back(5);  // tag map
    ASSERT_FALSE(t2.load(rs2));
    EXPECT_EQ(dump_of(t2), "{\"a\":{\"x\":1}}");
    ASSERT_FALSE(t2.put(keys({"a"}), "y", value(std::int64_t{2})));
    EXPECT_EQ(dump_of(t2), "{\"a\":{\"x\":1,\"y\":2}}");
    // But a restore naming the wrong node id for that husk is not
    // the husk's restore: it must not materialize a node. The
    // husk is local compact() state, so the verdict comes from
    // the general checks (see 041): the named node does not
    // exist here, the restore buffers, and nothing materializes.
    doc t3(6);
    ASSERT_FALSE(t3.load_snapshot(snapshot_of(s2)));
    auto rs3 = hdr(1);
    op_head(rs3, 5, 9, 9);  // map_restore
    oid(rs3, 0, 0);
    keyb(rs3, "a");
    oid(rs3, 99, 5);  // target: not the husked node
    rs3.push_back(5);  // tag map
    ASSERT_FALSE(t3.load(rs3));
    EXPECT_EQ(t3.pending_count(), 1u);
    EXPECT_EQ(dump_of(t3), "{}");
    EXPECT_EQ(t3.op_count(), 0u);
}

}  // namespace
