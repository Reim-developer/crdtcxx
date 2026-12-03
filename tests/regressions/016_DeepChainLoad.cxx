// 016_DeepChainLoad: loading a log that nests tens of thousands of
// maps deep took quadratic time (a crafted ~2.3 MB log needed
// ~41 s; extrapolated, a 200k-op log would take minutes).
//
// Bug: every applied op records a patch, and record_patch verified
// the op's holder chain by walking it to the root, link by link.
// For a chain nested N deep, op k paid an O(k) walk, so loading
// the log cost O(N^2) holder-chain walks (measured on the unfixed
// code: depth 4000 loaded in 116 ms, depth 16000 in 2.1 s, depth
// 30000 in 7.6 s — quadrupling per doubling). The visible state
// was always correct; only the load time blew up, which makes any
// peer-supplied log a denial-of-service vector.
//
// Fix: a link-epoch chain-stamp cache (doc.cxx record_patch,
// internal.hxx node stamps). A walk that verifies a chain stamps
// every node it visited with the doc's current link epoch; later
// walks stop at the first stamped node and only collect its list
// indices. Any op that breaks or heals an existing link bumps the
// epoch, invalidating every stamp at once, while pure creations
// bump nothing — so a deep nesting chain loads in linear time
// (depth 60000 in ~94 ms). The first case below is the teeth: it
// times the load of a hand-built 60000-deep log against a bound
// the unfixed code misses by ~16x and the fixed code beats by
// ~27x. The second case pins the part of the fix that is easy to
// get wrong: when a walk stops at a stamped node, the list
// indices above it are apply-time values that still have to be
// recorded, so patches drained after loading a mixed map/list
// chain must carry the exact alternating key/index targets.
//
// Fix commit: e84a787 (holder-chain verification is cached
// behind a link epoch: verified chains are stamped, and any op
// that breaks or heals an existing link bumps the epoch).
//
// Note: correctness at depth 60000 is checked through
// state_vector() and get() of the leaf scalar, not dump() —
// dump() materializes the tree recursively, which is a stack
// hazard at this depth on any build, fixed or not. Draining
// patches from the deep doc is likewise avoided: 60001 patches
// with full-depth targets are O(N^2) output by construction.
#include "crdtcxx/crdtcxx.hxx"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

namespace {

using namespace crdt;

// Byte helpers for the hand-built deep log (same style as 012).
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

// A log of n map_put ops nesting one map under key "n" per op
// (op i's parent is the node op i-1 created; op 1's parent is the
// root), then one scalar put "leaf" = 42 in the deepest map.
std::vector<std::uint8_t> deep_log(std::uint64_t n) {
    std::vector<std::uint8_t> b{'C', 'R', 'D', 'T'};
    u16(b, 2);
    u32(b, static_cast<std::uint32_t>(n + 1));
    for (std::uint64_t i = 1; i <= n; ++i) {
        oid(b, i, 1);                  // op id
        u64(b, i - 1);                 // prev_lamport
        b.push_back(0);                // map_put
        oid(b, i - 1, i == 1 ? 0 : 1); // parent (root for i == 1)
        keyb(b, "n");
        b.push_back(5);                // tag map
    }
    oid(b, n + 1, 1);
    u64(b, n);                         // prev_lamport
    b.push_back(0);                    // map_put
    oid(b, n, 1);
    keyb(b, "leaf");
    b.push_back(2);                    // tag int
    u64(b, 42);
    return b;
}

path deep_path(std::uint64_t n, const char* last) {
    path p;
    p.reserve(static_cast<std::size_t>(n) + 1);
    for (std::uint64_t i = 0; i < n; ++i)
        p.push_back(path_segment::key_of("n"));
    p.push_back(path_segment::key_of(last));
    return p;
}

std::string dump_of(doc& d) {
    std::string out;
    EXPECT_FALSE(d.dump(out));
    return out;
}

TEST(Regression016, DeepChainLoadIsLinear) {
    constexpr std::uint64_t kDepth = 60000;
    const std::vector<std::uint8_t> bytes = deep_log(kDepth);

    doc d(7);
    const auto t0 = std::chrono::steady_clock::now();
    const std::error_code ec = d.load(bytes);
    const auto t1 = std::chrono::steady_clock::now();
    ASSERT_FALSE(ec);
    const double ms =
        std::chrono::duration<double, std::milli>(t1 - t0).count();
    std::printf("016 deep load (depth %llu): %.1f ms\n",
                static_cast<unsigned long long>(kDepth), ms);
    // Unfixed: ~41 s (quadratic). Fixed: ~94 ms (linear). The
    // 2500 ms bound separates them by ~16x and ~27x respectively
    // (and still clears a Debug+ASan build, which loads in
    // ~1.2 s). Under sanitizers the bound scales up; the
    // quadratic time scales with it and stays far above.
#ifdef CRDTCXX_UNDER_SANITIZERS
    EXPECT_LT(ms, 20000.0);
#else
    EXPECT_LT(ms, 2500.0);
#endif

    // The loaded state is exactly the log's state.
    crdt::state_vector sv;
    ASSERT_FALSE(d.state_vector(sv));
    ASSERT_EQ(sv.size(), 1u);
    EXPECT_EQ(sv[1].lamport, kDepth + 1);
    value v;
    ASSERT_FALSE(d.get(deep_path(kDepth, "leaf"), v));
    ASSERT_EQ(v.type(), value::kind::integer);
    EXPECT_EQ(std::get<std::int64_t>(v.data), 42);
    EXPECT_EQ(d.get(deep_path(kDepth, "missing"), v),
              make_error_code(errc::not_found));
    // The log round-trips: the hand-crafted bytes are wire
    // version 2, so the re-save is version 3 — loading it into
    // a fresh doc reproduces the state, and saving that is
    // byte-identical.
    std::vector<std::uint8_t> resaved;
    ASSERT_FALSE(d.save(resaved));
    crdt::doc d2(9);
    ASSERT_FALSE(d2.load(resaved));
    EXPECT_EQ(d2.op_count(), d.op_count());
    crdt::state_vector sv2;
    ASSERT_FALSE(d2.state_vector(sv2));
    EXPECT_EQ(sv2, sv);
    value v2;
    ASSERT_FALSE(d2.get(deep_path(kDepth, "leaf"), v2));
    EXPECT_EQ(std::get<std::int64_t>(v2.data), 42);
    std::vector<std::uint8_t> resaved2;
    ASSERT_FALSE(d2.save(resaved2));
    EXPECT_EQ(resaved2, resaved);

    // A local mutation at full depth still lands and reads back.
    path parent;
    parent.reserve(static_cast<std::size_t>(kDepth));
    for (std::uint64_t i = 0; i < kDepth; ++i)
        parent.push_back(path_segment::key_of("n"));
    ASSERT_FALSE(d.put(parent, "leaf", value(std::int64_t{43})));
    ASSERT_FALSE(d.get(deep_path(kDepth, "leaf"), v));
    EXPECT_EQ(std::get<std::int64_t>(v.data), 43);
}

TEST(Regression016, PatchesAfterDeepMixedLoadAreExact) {
    // 400 levels of list -> map -> list -> map ..., built through
    // the public API, then saved and loaded into a fresh doc.
    constexpr int kLevels = 400;
    doc a(1);
    path p;
    for (int i = 0; i < kLevels; ++i) {
        ASSERT_FALSE(a.make_list(p, "l"));
        p.push_back(path_segment::key_of("l"));
        ASSERT_FALSE(a.make_map_at(p, 0));
        p.push_back(path_segment::index_of(0));
    }
    ASSERT_FALSE(a.put(p, "leaf", value(std::int64_t{42})));

    std::vector<std::uint8_t> bytes;
    ASSERT_FALSE(a.save(bytes));
    doc b(2);
    ASSERT_FALSE(b.load(bytes));
    EXPECT_EQ(dump_of(b), dump_of(a));

    // Every load patch drains, in apply order, with the exact
    // alternating key/index target — including the list indices
    // collected above stamped nodes.
    std::vector<patch> patches;
    ASSERT_FALSE(b.take_patches(patches));
    ASSERT_EQ(patches.size(), static_cast<std::size_t>(2 * kLevels + 1));
    EXPECT_EQ(patches[0].kind, patch_kind::make_list);
    ASSERT_EQ(patches[0].target.size(), 1u);
    EXPECT_FALSE(patches[0].target[0].is_index);
    EXPECT_EQ(patches[0].target[0].key, "l");
    EXPECT_EQ(patches[1].kind, patch_kind::make_map);
    ASSERT_EQ(patches[1].target.size(), 2u);
    EXPECT_TRUE(patches[1].target[1].is_index);
    EXPECT_EQ(patches[1].target[1].index, 0u);
    const patch& last = patches.back();
    EXPECT_EQ(last.kind, patch_kind::put);
    ASSERT_EQ(last.target.size(), static_cast<std::size_t>(2 * kLevels + 1));
    for (int i = 0; i < kLevels; ++i) {
        const path_segment& key_seg = last.target[2 * i];
        const path_segment& idx_seg = last.target[2 * i + 1];
        EXPECT_FALSE(key_seg.is_index);
        EXPECT_EQ(key_seg.key, "l");
        EXPECT_TRUE(idx_seg.is_index);
        EXPECT_EQ(idx_seg.index, 0u);
    }
    EXPECT_FALSE(last.target.back().is_index);
    EXPECT_EQ(last.target.back().key, "leaf");
    EXPECT_EQ(last.new_value, value(std::int64_t{42}));
    const path last_target = last.target;  // copy: patches is reused below

    // A local mutation at full depth after the load records one
    // patch with the same exact target (the stamped-chain path).
    ASSERT_FALSE(b.put(p, "leaf", value(std::int64_t{43})));
    patches.clear();
    ASSERT_FALSE(b.take_patches(patches));
    ASSERT_EQ(patches.size(), 1u);
    EXPECT_EQ(patches[0].kind, patch_kind::put);
    EXPECT_EQ(patches[0].target, last_target);
    EXPECT_EQ(patches[0].new_value, value(std::int64_t{43}));
}

}  // namespace
