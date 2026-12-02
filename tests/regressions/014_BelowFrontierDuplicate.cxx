// 014_BelowFrontierDuplicate: a below-frontier op a pending op
// referenced was always treated as needed and applied, even when
// its effect was already in the state (a node materialized by a
// loaded snapshot): it applied as a no-op but was still recorded,
// inflating the log and the save bytes asymmetrically against a
// peer that never held the duplicate. And the genuinely-missing
// case only worked if the op materialized what was missing — but a
// snapshot keeps a dropped container as a husk (element or entry
// with no child), which the creation and restore paths treated as
// already-there and no-opped on, so a pending op into it could
// never resolve and a restore of it was lost or came back as a
// container the doc could not write into.
//
// Fix commit: d030ff1 (Do not record below-frontier ops whose
// effect is already present).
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
// list_insert = 2, list_remove = 3, map_put = 0, map_restore = 9,
// list_restore = 8; payload tags: integer = 2, map = 5).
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

TEST(BelowFrontierDuplicate, PresentEffectIsIgnored) {
    doc s(5);
    ASSERT_FALSE(s.make_list({}, "items"));
    ASSERT_FALSE(s.insert(keys({"items"}), 0, value(std::int64_t{7})));
    doc t(6);
    ASSERT_FALSE(t.load_snapshot(snapshot_of(s)));
    // A remove for the element applies and is recorded.
    auto rm2 = hdr(1);
    op_head(rm2, 3, 9, 3);  // list_remove
    oid(rm2, 1, 5);         // parent: the list
    oid(rm2, 2, 5);         // target: the element
    ASSERT_FALSE(t.load(rm2));
    ASSERT_EQ(dump_of(t), "{\"items\":[]}");
    ASSERT_EQ(t.op_count(), 1u);
    // A forged remove for an element id that never existed pends:
    // its parent is the list, so it references the list's creation
    // op — which is below t's frontier.
    auto rm3 = hdr(1);
    op_head(rm3, 4, 9, 3);  // list_remove
    oid(rm3, 1, 5);         // parent: the list
    oid(rm3, 99, 5);        // target: never existed (99 > frontier)
    ASSERT_FALSE(t.load(rm3));
    ASSERT_EQ(t.pending_count(), 1u);
    // The list's creation op arrives, below t's frontier. Its
    // effect (the list) is already in the state, so it is a plain
    // duplicate: ignored, not recorded.
    auto dup = hdr(1);
    op_head(dup, 1, 5, 0);  // map_put
    oid(dup, 0, 0);         // parent: root
    keyb(dup, "items");
    dup.push_back(6);       // tag list
    ASSERT_FALSE(t.load(dup));
    EXPECT_EQ(t.op_count(), 1u);  // only the remove applied
    EXPECT_EQ(t.pending_count(), 1u);
    EXPECT_EQ(dump_of(t), "{\"items\":[]}");
}

TEST(BelowFrontierDuplicate, MissingEffectStillResolvesPending) {
    doc s(5);
    ASSERT_FALSE(s.make_list({}, "items"));
    ASSERT_FALSE(s.make_map_at(keys({"items"}), 0));  // (2,5)
    ASSERT_FALSE(s.put(path{path_segment::key_of("items"),
                            path_segment::index_of(0)},
                       "x", value(std::int64_t{1})));  // (3,5)
    ASSERT_FALSE(s.remove(path{path_segment::key_of("items"),
                               path_segment::index_of(0)}));  // (4,5)
    ASSERT_FALSE(s.compact({{5, {4, 0}}}));  // drops the orphaned map
    doc t(6);
    ASSERT_FALSE(t.load_snapshot(snapshot_of(s)));
    ASSERT_EQ(dump_of(t), "{\"items\":[]}");
    // A peer's put into the dropped map applies to the
    // retained interior: invisible, but recorded.
    auto put = hdr(1);
    op_head(put, 5, 9, 0);  // map_put
    oid(put, 2, 5);         // parent: the dropped map
    keyb(put, "y");
    tag_int(put, 2);
    ASSERT_FALSE(t.load(put));
    ASSERT_EQ(t.pending_count(), 0u);
    // The map's creation op arrives, below t's frontier. Its effect
    // is genuinely absent, so it counts as needed: it applies and
    // the node comes back (still unreachable — the element stays
    // removed), with the put already inside it.
    auto ins = hdr(1);
    op_head(ins, 2, 5, 2);  // list_insert
    oid(ins, 1, 5);         // parent: the list
    oid(ins, 0, 0);         // after: root
    ins.push_back(5);       // tag map
    ASSERT_FALSE(t.load(ins));
    EXPECT_EQ(t.pending_count(), 0u);
    EXPECT_EQ(t.op_count(), 2u);
    EXPECT_EQ(dump_of(t), "{\"items\":[]}");
}

TEST(BelowFrontierDuplicate, ListRestoreBringsBackHuskedNode) {
    doc s(5);
    ASSERT_FALSE(s.make_list({}, "items"));
    ASSERT_FALSE(s.make_map_at(keys({"items"}), 0));  // (2,5)
    ASSERT_FALSE(s.remove(path{path_segment::key_of("items"),
                               path_segment::index_of(0)}));  // (3,5)
    ASSERT_FALSE(s.compact({{5, {3, 0}}}));
    doc t(6);
    ASSERT_FALSE(t.load_snapshot(snapshot_of(s)));
    ASSERT_EQ(dump_of(t), "{\"items\":[]}");
    auto rs = hdr(1);
    op_head(rs, 5, 9, 8);  // list_restore
    oid(rs, 1, 5);         // parent: the list
    oid(rs, 2, 5);         // target: the husked element
    rs.push_back(5);       // tag map
    ASSERT_FALSE(t.load(rs));
    EXPECT_EQ(dump_of(t), "{\"items\":[{}]}");
    ASSERT_FALSE(t.put(path{path_segment::key_of("items"),
                            path_segment::index_of(0)},
                       "y", value(std::int64_t{2})));
    EXPECT_EQ(dump_of(t), "{\"items\":[{\"y\":2}]}");
}

TEST(BelowFrontierDuplicate, MapRestoreBringsBackHuskedNode) {
    doc s(5);
    ASSERT_FALSE(s.make_map({}, "a"));  // (1,5)
    ASSERT_FALSE(s.put(keys({"a"}), "x", value(std::int64_t{1})));  // (2,5)
    ASSERT_FALSE(s.remove(keys({"a"})));                             // (3,5)
    ASSERT_FALSE(s.compact({{5, {3, 0}}}));
    doc t(6);
    ASSERT_FALSE(t.load_snapshot(snapshot_of(s)));
    ASSERT_EQ(dump_of(t), "{}");
    auto rs = hdr(1);
    op_head(rs, 5, 9, 9);  // map_restore
    oid(rs, 0, 0);         // parent: root
    keyb(rs, "a");
    oid(rs, 1, 5);         // target: the husked map
    rs.push_back(5);       // tag map
    ASSERT_FALSE(t.load(rs));
    EXPECT_EQ(t.pending_count(), 0u);
    EXPECT_EQ(dump_of(t), "{\"a\":{\"x\":1}}");
    ASSERT_FALSE(t.put(keys({"a"}), "y", value(std::int64_t{2})));
    EXPECT_EQ(dump_of(t), "{\"a\":{\"x\":1,\"y\":2}}");
}

}  // namespace
