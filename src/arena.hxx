#pragma once

// Bump-allocating arena for doc-owned objects that live for the doc's
// lifetime (nodes, list elements). Allocation is a pointer bump — no
// per-object malloc, no free-list — and everything is released at
// once by clear(). Objects are NOT destroyed by the arena: the doc
// runs their destructors explicitly before clear() (node::~node()
// destroys its list elements; impl::~impl() destroys its nodes),
// because a node/element's members (vectors, flat maps, payload
// strings) own heap storage that must be freed individually. The
// arena only owns the raw bytes the objects themselves sit in.
//
// Allocation is NOT thread-safe (a doc is single-threaded by
// design) and NOT exception-safe beyond the doc's guard(): allocate()
// may throw std::bad_alloc, which guard() turns into no_memory.

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace crdt::detail {

class arena {
public:
    static constexpr std::size_t k_block_size = 64 * 1024;

    arena() = default;
    arena(const arena&) = delete;
    arena& operator=(const arena&) = delete;
    arena(arena&& o) noexcept
        : blocks_(std::move(o.blocks_)), cur_(o.cur_), used_(o.used_) {
        o.cur_ = nullptr;
        o.used_ = 0;
    }
    arena& operator=(arena&& o) noexcept {
        if (this != &o) {
            clear();
            blocks_ = std::move(o.blocks_);
            cur_ = o.cur_;
            used_ = o.used_;
            o.cur_ = nullptr;
            o.used_ = 0;
        }
        return *this;
    }
    ~arena() { clear(); }

    // Carve `size` bytes at `align` (a power of two, e.g. alignof(T)).
    // The returned memory is uninitialized; the caller placement-news
    // the object into it. Never returns nullptr (throws on OOM).
    void* allocate(std::size_t size, std::size_t align) {
        if (cur_ != nullptr) {
            const std::uintptr_t base =
                reinterpret_cast<std::uintptr_t>(cur_ + used_);
            const std::uintptr_t aligned = (base + align - 1) & ~(align - 1);
            const std::size_t offset = static_cast<std::size_t>(
                aligned - reinterpret_cast<std::uintptr_t>(cur_));
            if (offset + size <= k_block_size) {
                used_ = offset + size;
                return reinterpret_cast<void*>(aligned);
            }
        }
        // Fresh block. Oversized requests get a dedicated block big
        // enough for the object plus its alignment slack.
        const std::size_t need = size + align;
        const std::size_t block = need > k_block_size ? need : k_block_size;
        auto* fresh = new std::uint8_t[block];
        blocks_.push_back(fresh);
        cur_ = fresh;
        const std::uintptr_t first =
            (reinterpret_cast<std::uintptr_t>(cur_) + align - 1) &
            ~(align - 1);
        used_ = static_cast<std::size_t>(
                    first - reinterpret_cast<std::uintptr_t>(cur_)) +
                size;
        return reinterpret_cast<void*>(first);
    }

    // Release every block. Objects in the arena must already have
    // had their destructors run (see the header comment).
    void clear() noexcept {
        for (std::uint8_t* block : blocks_) delete[] block;
        blocks_.clear();
        cur_ = nullptr;
        used_ = 0;
    }

    std::size_t blocks() const noexcept { return blocks_.size(); }

private:
    std::vector<std::uint8_t*> blocks_;
    std::uint8_t* cur_ = nullptr;  // current block (last in blocks_)
    std::size_t used_ = 0;         // bytes carved from cur_ so far
};

}  // namespace crdt::detail
