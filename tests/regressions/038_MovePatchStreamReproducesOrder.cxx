// 038_MovePatchStreamReproducesOrder: applying move patches
// in order (remove at from_index, insert at to_index) must
// reproduce the visible sequence exactly — including when
// one move relocates a whole subtree segment or reshapes a
// claim cycle, where several elements change place.
//
// Bug guarded against: emitting a single move patch for the
// moved element alone. Its visible descendants travel with
// it as a segment, and a cycle reshuffle can relocate a
// second segment; a one-element patch stream then leaves
// the consumer's mirror permanently out of order while the
// doc itself is converged.
//
// Fix: a move records one patch per visible element whose
// position changes, in coordinates the mirror is in when
// it applies that patch (segment relocation for acyclic
// moves, a position-by-position transform after a rebuild).
#include "crdtcxx/crdtcxx.hxx"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace {

crdt::value* navigate(crdt::value& root, const crdt::path& p) {
    crdt::value* cur = &root;
    for (const crdt::path_segment& seg : p) {
        if (seg.is_index) {
            if (cur->type() != crdt::value::kind::list) return nullptr;
            auto& l = std::get<crdt::value::list>(cur->data);
            if (seg.index >= l.size()) return nullptr;
            cur = &l[seg.index];
        } else {
            if (cur->type() != crdt::value::kind::map) return nullptr;
            auto& m = std::get<crdt::value::map>(cur->data);
            auto it = m.find(seg.key);
            if (it == m.end()) return nullptr;
            cur = &it->second;
        }
    }
    return cur;
}

bool apply_patch(crdt::value& root, const crdt::patch& p) {
    using kind = crdt::patch_kind;
    if (p.kind == kind::move) {
        crdt::value* v = navigate(root, p.target);
        if (v == nullptr || v->type() != crdt::value::kind::list)
            return false;
        auto& l = std::get<crdt::value::list>(v->data);
        if (p.from_index >= l.size() || p.to_index >= l.size())
            return false;
        crdt::value moved = std::move(l[p.from_index]);
        l.erase(l.begin() + static_cast<std::ptrdiff_t>(p.from_index));
        l.insert(l.begin() + static_cast<std::ptrdiff_t>(p.to_index),
                 std::move(moved));
        return true;
    }
    if (p.target.empty()) return false;
    const crdt::path parent_path(p.target.begin(), p.target.end() - 1);
    crdt::value* parent = navigate(root, parent_path);
    if (parent == nullptr) return false;
    const crdt::path_segment& last = p.target.back();
    switch (p.kind) {
        case kind::put:
        case kind::make_map:
        case kind::make_list:
        case kind::make_counter:
        case kind::make_text:
            if (last.is_index) {
                if (parent->type() != crdt::value::kind::list) return false;
                auto& l = std::get<crdt::value::list>(parent->data);
                if (last.index > l.size()) return false;
                l.insert(l.begin() + static_cast<std::ptrdiff_t>(last.index),
                         p.new_value);
            } else {
                if (parent->type() != crdt::value::kind::map) return false;
                std::get<crdt::value::map>(parent->data)[last.key] =
                    p.new_value;
            }
            return true;
        case kind::insert: {
            if (!last.is_index ||
                parent->type() != crdt::value::kind::list)
                return false;
            auto& l = std::get<crdt::value::list>(parent->data);
            if (last.index > l.size()) return false;
            l.insert(l.begin() + static_cast<std::ptrdiff_t>(last.index),
                     p.new_value);
            return true;
        }
        case kind::remove:
            if (last.is_index) {
                if (parent->type() != crdt::value::kind::list) return false;
                auto& l = std::get<crdt::value::list>(parent->data);
                if (last.index >= l.size()) return false;
                l.erase(l.begin() + static_cast<std::ptrdiff_t>(last.index));
            } else {
                if (parent->type() != crdt::value::kind::map) return false;
                if (std::get<crdt::value::map>(parent->data).erase(last.key) == 0)
                    return false;
            }
            return true;
        default:
            return false;  // this scenario emits no other kinds
    }
}

struct peer {
    crdt::doc doc;
    crdt::value mirror = crdt::value{crdt::value::map{}};
    explicit peer(std::uint64_t actor) : doc(actor) {}
};

void drain_check(peer& p, const char* ctx) {
    std::vector<crdt::patch> patches;
    ASSERT_FALSE(p.doc.take_patches(patches)) << ctx;
    for (const crdt::patch& patch : patches)
        ASSERT_TRUE(apply_patch(p.mirror, patch))
            << ctx << " kind=" << static_cast<int>(patch.kind);
    crdt::value current;
    ASSERT_FALSE(p.doc.get({}, current)) << ctx;
    EXPECT_EQ(p.mirror, current) << ctx;
}

void sync(peer& from, peer& to, const char* ctx) {
    std::vector<std::uint8_t> bytes;
    ASSERT_FALSE(from.doc.save(bytes));
    ASSERT_FALSE(to.doc.load(bytes));
    drain_check(to, ctx);
}

}  // namespace

TEST(Regression038, MirrorSurvivesMovesCyclesAndNesting) {
    peer a(1), b(2);
    ASSERT_FALSE(a.doc.make_list({}, "items"));
    drain_check(a, "make_list");
    for (int i = 0; i < 5; ++i) {
        ASSERT_FALSE(a.doc.insert({"items"}, static_cast<std::size_t>(i),
                                  crdt::value{std::string(1, static_cast<char>('a' + i))}));
        drain_check(a, "insert");
    }
    sync(a, b, "initial sync");

    // Segment move: a carries its chain b, c, d, e with it;
    // moving e to the head lifts it out of the chain.
    ASSERT_FALSE(a.doc.move({"items"}, 4, 0));
    drain_check(a, "e to head");
    // Cycle-forming: a behind its descendant d.
    ASSERT_FALSE(a.doc.move({"items"}, 1, 4));
    drain_check(a, "cycle form");
    sync(a, b, "cycle sync");
    // Concurrent moves on both peers, then merge.
    ASSERT_FALSE(a.doc.move({"items"}, 0, 3));
    drain_check(a, "a concurrent move");
    ASSERT_FALSE(b.doc.move({"items"}, 4, 1));
    drain_check(b, "b concurrent move");
    sync(a, b, "merge a->b");
    sync(b, a, "merge b->a");
    // Delete + move + restore interleavings: A removes an
    // element, moves another, syncs, then undoes both (the
    // move first, then the remove — restoring the element).
    ASSERT_FALSE(a.doc.remove({"items", 1}));
    drain_check(a, "remove");
    ASSERT_FALSE(a.doc.move({"items"}, 3, 0));
    drain_check(a, "move after remove");
    sync(a, b, "delete sync");
    ASSERT_FALSE(a.doc.undo());
    drain_check(a, "undo move");
    ASSERT_FALSE(a.doc.undo());
    drain_check(a, "restore");
    sync(a, b, "restore sync");

    // A nested list: moves inside a list element, and a move
    // of the element holding the list.
    ASSERT_FALSE(a.doc.make_list_at({"items"}, 1));
    drain_check(a, "nested make_list");
    ASSERT_FALSE(a.doc.insert({"items", 1}, 0, crdt::value{"x"}));
    drain_check(a, "nested insert x");
    ASSERT_FALSE(a.doc.insert({"items", 1}, 1, crdt::value{"y"}));
    drain_check(a, "nested insert y");
    ASSERT_FALSE(a.doc.move({"items", 1}, 0, 1));
    drain_check(a, "nested move");
    ASSERT_FALSE(a.doc.move({"items"}, 1, 4));
    drain_check(a, "move holder element");
    sync(a, b, "nested sync");
    sync(b, a, "nested sync back");

    std::string da, db;
    ASSERT_FALSE(a.doc.dump(da));
    ASSERT_FALSE(b.doc.dump(db));
    EXPECT_EQ(da, db);
}
