// Allocator policy: a doc whose bulk storage comes from a
// pool you own.
//
// Shows basic_doc<Alloc> with a monotonic block pool: the
// doc's arena blocks (nodes, list elements) and op-log
// blocks bump through pool memory and are released with
// the pool, while the doc behaves exactly like a default
// crdt::doc — same ops, same saved bytes, same sync.
#include <crdtcxx/crdtcxx.hxx>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace {

// A monotonic pool: allocations bump through large blocks,
// deallocation is a no-op, everything frees at once.
struct pool_state {
    std::vector<void*> blocks;
    std::byte* cur = nullptr;
    std::size_t used = 0;
    std::size_t cap = 0;

    ~pool_state() {
        for (void* p : blocks) ::operator delete(p);
    }
    void* bump(std::size_t bytes, std::size_t align) {
        const auto base = reinterpret_cast<std::uintptr_t>(cur);
        const auto aligned = (base + used + align - 1) & ~(align - 1);
        const std::size_t offset =
            static_cast<std::size_t>(aligned - base);
        if (cur == nullptr || offset + bytes > cap) {
            const std::size_t block =
                bytes + align > (64u << 10) ? bytes + align : (64u << 10);
            cur = static_cast<std::byte*>(::operator new(block));
            blocks.push_back(cur);
            cap = block;
            used = 0;
            return bump(bytes, align);
        }
        used = offset + bytes;
        return reinterpret_cast<void*>(aligned);
    }
};

template <class T>
struct pool_allocator {
    using value_type = T;
    pool_state* st = nullptr;

    pool_allocator() = default;
    explicit pool_allocator(pool_state* s) noexcept : st(s) {}
    template <class U>
    pool_allocator(const pool_allocator<U>& o) noexcept : st(o.st) {}

    T* allocate(std::size_t n) {
        return static_cast<T*>(st->bump(n * sizeof(T), alignof(T)));
    }
    void deallocate(T*, std::size_t) noexcept {}
    bool operator==(const pool_allocator&) const noexcept = default;
};

}  // namespace

int main() {
    pool_state pool;
    crdt::basic_doc<pool_allocator<std::byte>> d(
        1, pool_allocator<std::byte>(&pool));

    if (d.edit()
            .make_list({}, "items")
            .insert({"items"}, 0, crdt::value{std::int64_t{1}})
            .insert({"items"}, 1, crdt::value{std::int64_t{2}})
            .done()) {
        std::printf("edit failed\n");
        return 1;
    }

    // The pool doc syncs with a default doc like any other.
    crdt::doc peer(2);
    std::vector<std::uint8_t> bytes;
    if (d.save(bytes) || peer.load(bytes)) {
        std::printf("sync failed\n");
        return 1;
    }
    std::string mine, theirs;
    if (d.dump(mine) || peer.dump(theirs)) return 1;
    std::printf("pool doc: %s\n", mine.c_str());
    std::printf("peer doc: %s\n", theirs.c_str());
    std::printf("pool blocks used: %zu\n", pool.blocks.size());
    return mine == theirs ? 0 : 1;
}
