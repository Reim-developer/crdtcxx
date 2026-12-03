// 004_MapRestoreHolderCycle: a map_restore whose target is the acted
// node or one of its ancestors must be rejected.
//
// Bug: validate_op's map_restore case accepted any existing node as
// the target, including the root (0,0) and ancestors of the acted
// node. apply_op then set the target's holder to the acted node, so
// the target contained itself: naming the root made the root its own
// holder, and naming an ancestor made a holder cycle. record_patch
// walks the holder chain to decide whether a patch is visible, so the
// record_patch after such a restore looped forever — doc::load()
// never returned on a 403-byte fuzz input (a 12-byte mutation of
// fuzz/corpus/undo_restore.hex). Found by the v0.9 fuzzer
// (timeout input repro-fuzz-v090/timeout-403b).
//
// Fix commit: b3687ee (validate_op now rejects a map_restore
// whose target is the acted node or any of its ancestors; the
// holder-chain walk always ends at the root in a valid doc).
// The fuzzer's bytes live in fuzz/corpus/map_restore_root_cycle.hex
// and are also covered by the corpus replay test.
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

void op_id(std::vector<std::uint8_t>& b, std::uint64_t lamport,
           std::uint64_t actor) {
    u64(b, lamport);
    u64(b, actor);
}

void key(std::vector<std::uint8_t>& b, const char* s) {
    std::size_t len = 0;
    while (s[len] != '\0') ++len;
    u32(b, static_cast<std::uint32_t>(len));
    for (std::size_t i = 0; i < len; ++i)
        b.push_back(static_cast<std::uint8_t>(s[i]));
}

std::vector<std::uint8_t> header(std::uint32_t count) {
    std::vector<std::uint8_t> b{'C', 'R', 'D', 'T'};
    u16(b, 1);
    u32(b, count);
    return b;
}

// One map_restore op: id (op_lamport, 1), acted node (parent), key,
// target, payload tag map. Wire byte 9 is map_restore.
std::vector<std::uint8_t> restore_log(std::uint64_t op_lamport,
                                      std::uint64_t parent_lamport,
                                      std::uint64_t parent_actor,
                                      std::uint64_t target_lamport,
                                      std::uint64_t target_actor,
                                      const char* k) {
    std::vector<std::uint8_t> b = header(1);
    op_id(b, op_lamport, 1);
    b.push_back(9);  // map_restore
    op_id(b, parent_lamport, parent_actor);
    key(b, k);
    op_id(b, target_lamport, target_actor);
    b.push_back(5);  // payload tag: map
    return b;
}

std::string dump(crdt::doc& d) {
    std::string out;
    EXPECT_FALSE(d.dump(out));
    return out;
}

TEST(Regression004, RestoreNamingSelfOrAncestorIsRejected) {
    // The fuzz input's shape, minimal: a restore naming the root
    // as its own target. On the unfixed code load() never returns.
    crdt::doc d(1);
    // The malformed restore is dropped and the load reports it.
    EXPECT_EQ(d.load(restore_log(7, 0, 0, 0, 0, "x")),
              crdt::make_error_code(crdt::errc::bad_data));
    EXPECT_EQ(d.op_count(), 0u);
    EXPECT_EQ(dump(d), "{}");
    // The doc stays usable: a later legit op applies normally.
    ASSERT_FALSE(d.put({}, "a", crdt::value(1)));
    EXPECT_EQ(dump(d), "{\"a\":1}");

    // The general form: a restore naming an ancestor of the acted
    // node. Node A is (1,1), node B is (2,1); restoring A under B
    // would make A contain itself through B.
    crdt::doc e(1);
    ASSERT_FALSE(e.make_map({}, "a"));
    ASSERT_FALSE(
        e.make_map({crdt::path_segment::key_of("a")}, "b"));
    EXPECT_EQ(dump(e), "{\"a\":{\"b\":{}}}");
    EXPECT_EQ(e.op_count(), 2u);
    // A strict-ancestor restore buffers instead of dropping
    // (see 041: the ancestor relation can change when a
    // later restore rewires a holder, so the verdict must
    // not depend on delivery order). It never applies while
    // the cycle would form, and the state is untouched.
    ASSERT_FALSE(e.load(restore_log(3, 2, 1, 1, 1, "a")));
    EXPECT_EQ(e.pending_count(), 1u);
    EXPECT_EQ(e.op_count(), 2u);
    EXPECT_EQ(dump(e), "{\"a\":{\"b\":{}}}");
}

}  // namespace
