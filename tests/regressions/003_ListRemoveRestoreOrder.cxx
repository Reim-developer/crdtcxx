// 003_ListRemoveRestoreOrder: a list_remove must win over an older
// list_restore no matter which op arrives first.
//
// Bug: list_remove/list_restore applied purely on the tombstoned
// flag, with no record of which op set it. A log whose remove has
// a larger op id than its restore gave different dumps depending
// on application order: loaded in file order (remove, then
// restore) the element came back, but save() re-emits ops sorted
// by id (restore, then remove), so reloading the save lost it.
// Two peers receiving the same pair in different orders diverged
// the same way. A snapshot had the same hole: it stored the flag
// but not the winning op, so a snapshot-loaded doc could re-show
// an element the log-loaded doc kept hidden.
//
// Fix commit: aa854bd (a list element records the op that last
// set its tombstone state, and a remove/restore only takes effect
// when its id exceeds it — the list analogue of map_entry.last_op;
// snapshots carry it in format version 2).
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

void i64(std::vector<std::uint8_t>& b, std::int64_t v) {
    u64(b, static_cast<std::uint64_t>(v));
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

void payload_int(std::vector<std::uint8_t>& b, std::int64_t v) {
    b.push_back(2);  // tag: int
    i64(b, v);
}

std::vector<std::uint8_t> header(std::uint32_t count) {
    std::vector<std::uint8_t> b{'C', 'R', 'D', 'T'};
    u16(b, 1);
    u32(b, count);
    return b;
}

// Insert 7 into a list, remove it with a large lamport, restore it
// with a small one. File order applies remove-then-restore; the
// sorted save order applies restore-then-remove.
std::vector<std::uint8_t> remove_restore_log() {
    std::vector<std::uint8_t> b = header(4);
    op_id(b, 1, 1);
    b.push_back(0);  // map_put
    op_id(b, 0, 0);
    key(b, "items");
    b.push_back(6);  // tag: list
    op_id(b, 2, 1);
    b.push_back(2);  // list_insert
    op_id(b, 1, 1);
    op_id(b, 0, 0);
    payload_int(b, 7);
    op_id(b, 100, 1);
    b.push_back(3);  // list_remove
    op_id(b, 1, 1);
    op_id(b, 2, 1);
    op_id(b, 3, 1);
    b.push_back(8);  // list_restore (wire byte 8)
    op_id(b, 1, 1);
    op_id(b, 2, 1);
    payload_int(b, 7);
    return b;
}

// One restore from another actor, older than the remove above.
std::vector<std::uint8_t> lone_restore_log() {
    std::vector<std::uint8_t> b = header(1);
    op_id(b, 6, 2);
    b.push_back(8);  // list_restore (wire byte 8)
    op_id(b, 1, 1);
    op_id(b, 2, 1);
    payload_int(b, 7);
    return b;
}

std::string dump(crdt::doc& d) {
    std::string out;
    EXPECT_FALSE(d.dump(out));
    return out;
}

std::vector<std::uint8_t> save(crdt::doc& d) {
    std::vector<std::uint8_t> out;
    EXPECT_FALSE(d.save(out));
    return out;
}

TEST(Regression003, RemoveBeatsOlderRestoreInAnyOrder) {
    crdt::doc d(1);
    ASSERT_FALSE(d.load(remove_restore_log()));
    EXPECT_EQ(d.op_count(), 4u);
    // The remove (100,1) beats the restore (3,1) by op id.
    EXPECT_EQ(dump(d), "{\"items\":[]}");
    crdt::doc reloaded(2);
    ASSERT_FALSE(reloaded.load(save(d)));
    EXPECT_EQ(dump(reloaded), "{\"items\":[]}");
}

TEST(Regression003, SnapshotKeepsTheTombstoneWinner) {
    crdt::doc a(1);
    ASSERT_FALSE(a.load(remove_restore_log()));
    std::vector<std::uint8_t> snap;
    ASSERT_FALSE(a.snapshot(snap));
    crdt::doc b(2);
    ASSERT_FALSE(b.load_snapshot(snap));
    EXPECT_EQ(dump(b), "{\"items\":[]}");
    // A restore older than the remove must stay hidden on both
    // docs, whether the state came from the log or a snapshot.
    ASSERT_FALSE(a.load(lone_restore_log()));
    EXPECT_EQ(dump(a), "{\"items\":[]}");
    ASSERT_FALSE(b.load(lone_restore_log()));
    EXPECT_EQ(dump(b), "{\"items\":[]}");
}

}  // namespace
