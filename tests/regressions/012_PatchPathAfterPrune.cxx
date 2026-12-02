// 012_PatchPathAfterPrune: take_patches() failed with internal_error
// after a snapshot load or a compact, whenever the drained change sat
// inside a nested container whose creating op was no longer in the
// log; and after a map_restore moved a node to a new key, the drained
// patch reported the stale creation key instead of the new one.
//
// Bug: the drain rebuilt a patch's path by walking the creating ops
// in the log. After load_snapshot() or compact() those ops are gone
// (the containers survive, their history does not), so every drain
// after a nested mutation failed — and the failing record stayed
// queued, so every later drain failed too. A cross-key map_restore
// left the same walk reporting the key the node was created under,
// not the key it lives under now, so a mirror applying the patches
// would misplace the change. The visible state was always correct;
// only the patch drain was broken.
//
// Fix commit: eed4994 (Resolve patch paths through holder links,
// not the op log).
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

bool has_target(const std::vector<patch>& patches, patch_kind kind,
                const path& target) {
    for (const auto& p : patches) {
        if (p.kind != kind || p.target.size() != target.size()) continue;
        bool match = true;
        for (std::size_t i = 0; i < target.size(); ++i) {
            if (p.target[i].is_index != target[i].is_index ||
                (!target[i].is_index &&
                 p.target[i].key != target[i].key)) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

// Byte helpers for the hand-built map_restore in CrossKeyRestore.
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

TEST(PatchPathAfterPrune, SnapshotThenNestedMutationDrains) {
    doc a(1);
    ASSERT_FALSE(a.make_map({}, "m"));
    ASSERT_FALSE(a.put(keys({"m"}), "x", value(std::int64_t{1})));
    std::vector<std::uint8_t> snap;
    ASSERT_FALSE(a.snapshot(snap));
    doc b(2);
    ASSERT_FALSE(b.load_snapshot(snap));
    ASSERT_FALSE(b.put(keys({"m"}), "y", value(std::int64_t{2})));
    EXPECT_EQ(dump_of(b), "{\"m\":{\"x\":1,\"y\":2}}");
    std::vector<patch> patches;
    ASSERT_FALSE(b.take_patches(patches));
    ASSERT_EQ(patches.size(), 1u);
    EXPECT_TRUE(has_target(patches, patch_kind::put, keys({"m", "y"})));
}

TEST(PatchPathAfterPrune, CompactThenNestedMapMutationDrains) {
    doc a(1);
    ASSERT_FALSE(a.make_map({}, "m"));
    ASSERT_FALSE(a.put(keys({"m"}), "x", value(std::int64_t{1})));
    ASSERT_FALSE(a.put({}, "z", value(std::int64_t{9})));
    ASSERT_FALSE(a.put(keys({"m"}), "w", value(std::int64_t{2})));
    ASSERT_FALSE(a.compact({{1, {3, 0}}}));
    ASSERT_FALSE(a.put(keys({"m"}), "y", value(std::int64_t{5})));
    EXPECT_EQ(dump_of(a), "{\"m\":{\"w\":2,\"x\":1,\"y\":5},\"z\":9}");
    std::vector<patch> patches;
    ASSERT_FALSE(a.take_patches(patches));
    EXPECT_TRUE(has_target(patches, patch_kind::put, keys({"m", "y"})));
}

TEST(PatchPathAfterPrune, CompactThenListMutationDrains) {
    doc a(1);
    ASSERT_FALSE(a.make_list({}, "items"));
    ASSERT_FALSE(a.insert(keys({"items"}), 0, value(std::int64_t{1})));
    ASSERT_FALSE(a.put({}, "z", value(std::int64_t{9})));
    ASSERT_FALSE(a.insert(keys({"items"}), 1, value(std::int64_t{2})));
    ASSERT_FALSE(a.compact({{1, {3, 0}}}));
    ASSERT_FALSE(a.insert(keys({"items"}), 2, value(std::int64_t{3})));
    EXPECT_EQ(dump_of(a), "{\"items\":[1,2,3],\"z\":9}");
    std::vector<patch> patches;
    ASSERT_FALSE(a.take_patches(patches));
    ASSERT_EQ(patches.size(), 2u);
    // The surviving pre-compact insert drains with its recorded
    // index, and the new insert drains at index 2.
    bool at_two = false;
    for (const auto& p : patches) {
        if (p.kind == patch_kind::insert && p.target.size() == 2 &&
            !p.target[0].is_index && p.target[0].key == "items" &&
            p.target[1].is_index && p.target[1].index == 2)
            at_two = true;
    }
    EXPECT_TRUE(at_two);
}

TEST(PatchPathAfterPrune, CrossKeyRestoreReportsNewKey) {
    doc a(1);
    ASSERT_FALSE(a.make_map({}, "a"));  // op (1,1) creates node M
    ASSERT_FALSE(a.put(keys({"a"}), "x", value(std::int64_t{1})));
    // LWW overwrite: "a" is now a scalar and M is orphaned.
    ASSERT_FALSE(a.put({}, "a", value(std::int64_t{9})));
    EXPECT_EQ(dump_of(a), "{\"a\":9}");
    // Hand-built map_restore: parent root, key "b", target M (1,1),
    // tag map. Restoring an orphaned node under a new key is legal.
    std::vector<std::uint8_t> r{'C', 'R', 'D', 'T'};
    u16(r, 1);
    u32(r, 1);
    oid(r, 4, 1);    // op id
    r.push_back(9);  // map_restore (wire byte 9; list_restore is 8)
    oid(r, 0, 0);    // parent root
    keyb(r, "b");    // new key
    oid(r, 1, 1);    // target M
    r.push_back(5);  // tag map
    ASSERT_FALSE(a.load(r));
    EXPECT_EQ(dump_of(a), "{\"a\":9,\"b\":{\"x\":1}}");
    ASSERT_FALSE(a.put(keys({"b"}), "y", value(std::int64_t{2})));
    std::vector<patch> patches;
    ASSERT_FALSE(a.take_patches(patches));
    // The put into "b" must report ["b","y"], not ["a","y"].
    EXPECT_TRUE(has_target(patches, patch_kind::put, keys({"b", "y"})));
    EXPECT_FALSE(has_target(patches, patch_kind::put, keys({"a", "y"})));
}

}  // namespace
