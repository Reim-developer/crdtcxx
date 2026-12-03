// 044_AllocatorDocRoundTrip: a basic_doc<Alloc> must behave
// exactly like a default doc — same dumps, same saved
// bytes, same sync convergence — while its bulk storage
// (arena blocks, op-log blocks) goes through Alloc and is
// released through it, including after a move.
//
// Bug guarded against: the allocator hooks never reaching
// the arena/op-log (a counting allocator would see zero
// allocations and the feature would be inert), a block
// freed through the wrong allocator after a move (the
// hooks' state still pointing at the moved-from doc's
// allocator), and any behavioral divergence between an
// allocator doc and a default doc fed the same ops.
//
// Fix: basic_doc routes its allocator through type-erased
// hooks into the arena and op-log block allocators, and
// re-registers the hooks against the moved-to allocator
// on move.
#include "crdtcxx/crdtcxx.hxx"

#include <gtest/gtest.h>

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace {

struct counting_state {
    std::size_t allocations = 0;
    std::size_t outstanding = 0;
};

template <class T>
struct counting_allocator {
    using value_type = T;
    counting_state* st = nullptr;

    counting_allocator() = default;
    explicit counting_allocator(counting_state* s) noexcept : st(s) {}
    template <class U>
    counting_allocator(const counting_allocator<U>& o) noexcept
        : st(o.st) {}

    T* allocate(std::size_t n) {
        ++st->allocations;
        ++st->outstanding;
        return std::allocator<T>{}.allocate(n);
    }
    void deallocate(T* p, std::size_t n) noexcept {
        --st->outstanding;
        std::allocator<T>{}.deallocate(p, n);
    }
    bool operator==(const counting_allocator&) const noexcept = default;
};

using counting_doc =
    crdt::basic_doc<counting_allocator<std::byte>>;

void fill(crdt::doc& d) {
    ASSERT_FALSE(d.make_map({}, "users"));
    ASSERT_FALSE(d.make_list({"users"}, "names"));
    for (int i = 0; i < 50; ++i)
        ASSERT_FALSE(d.insert({"users", "names"},
                              static_cast<std::size_t>(i),
                              crdt::value{std::int64_t{i}}));
    ASSERT_FALSE(d.put_counter({}, "hits"));
    ASSERT_FALSE(d.increment({"hits"}, 7));
    ASSERT_FALSE(d.make_text({}, "note"));
    ASSERT_FALSE(d.insert_text({"note"}, 0, "hello"));
}

template <class D>
std::string dump_of(D& d) {
    std::string out;
    EXPECT_FALSE(d.dump(out));
    return out;
}

}  // namespace

TEST(Regression044, AllocatorDocMatchesDefaultDoc) {
    crdt::doc plain(1);
    fill(plain);

    counting_state st;
    {
        counting_doc counted(1, counting_allocator<std::byte>(&st));
        // The same op stream, replayed through save/load.
        std::vector<std::uint8_t> bytes;
        ASSERT_FALSE(plain.save(bytes));
        ASSERT_FALSE(counted.load(bytes));
        EXPECT_EQ(dump_of(counted), dump_of(plain));

        // And back: the allocator doc's bytes load into a
        // default doc identically.
        std::vector<std::uint8_t> back;
        ASSERT_FALSE(counted.save(back));
        EXPECT_EQ(back, bytes);

        // The hooks reached the bulk allocators.
        EXPECT_GT(st.allocations, 0u);
        EXPECT_GT(st.outstanding, 0u);
    }
    // Every block came back through the allocator.
    EXPECT_EQ(st.outstanding, 0u);
}

TEST(Regression044, MovedAllocatorDocFreesThroughNewAllocator) {
    counting_state st;
    {
        counting_doc a(1, counting_allocator<std::byte>(&st));
        ASSERT_FALSE(a.make_list({}, "items"));
        for (int i = 0; i < 200; ++i)
            ASSERT_FALSE(a.insert({"items"},
                                  static_cast<std::size_t>(i),
                                  crdt::value{std::int64_t{i}}));
        counting_doc b(std::move(a));
        // Keep mutating after the move: new blocks allocate
        // through b's allocator, old ones free through it.
        ASSERT_FALSE(b.insert({"items"}, 0, crdt::value{std::int64_t{-1}}));
        std::string out;
        ASSERT_FALSE(b.dump(out));
    }
    EXPECT_EQ(st.outstanding, 0u);
}

TEST(Regression044, AllocatorDocSyncsWithDefaultDoc) {
    counting_state st;
    counting_doc a(1, counting_allocator<std::byte>(&st));
    crdt::doc b(2);
    ASSERT_FALSE(a.make_map({}, "cfg"));
    ASSERT_FALSE(a.put({"cfg"}, "level", crdt::value{std::int64_t{3}}));
    ASSERT_FALSE(b.put({}, "title", crdt::value{std::string{"x"}}));

    crdt::sync_session sa(a), sb(b);
    ASSERT_FALSE(sa.start());
    ASSERT_FALSE(sb.start());
    std::vector<std::uint8_t> msg;
    for (int round = 0; round < 100 && !(sa.converged() && sb.converged());
         ++round) {
        while (sa.take_outgoing(msg)) ASSERT_FALSE(sb.deliver(msg));
        while (sb.take_outgoing(msg)) ASSERT_FALSE(sa.deliver(msg));
    }
    EXPECT_TRUE(sa.converged());
    EXPECT_TRUE(sb.converged());
    EXPECT_EQ(dump_of(a), dump_of(b));
}
