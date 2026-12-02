#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <queue>
#include <utility>
#include <vector>

#include "internal.hxx"

namespace crdt::detail {

// The applied-op log: one chain per actor, each chain holding
// its ops in ascending Lamport order, plus a merged view in
// op-id order for saving. Ops apply in chain order per actor
// (an op applies only on top of its predecessor), so recording
// is an append; the sorted insert exists for the ops that
// apply out of Lamport order (unchained legacy ops, and
// below-frontier ops a snapshot repair replays). Lookup is a
// binary search in the actor's chain.
//
// Chain storage is chunked (fixed blocks of ops, allocated
// once and never moved): appending never relocates the ops
// already recorded, so the log holds no per-op allocation and
// no growth copies. Pointers into the log stay valid across
// inserts; they are invalidated only by erase/extract.
class op_log {
    static constexpr std::size_t kBlockOps = 256;
    static constexpr std::size_t kBlockShift = 8;
    static constexpr std::size_t kBlockMask = kBlockOps - 1;

    struct chain {
        std::vector<std::unique_ptr<op[]>> blocks;
        std::size_t count = 0;  // ops ever appended (incl. pruned)
        std::size_t head = 0;   // logical start (pruned prefix)

        op& at(std::size_t i) { return blocks[i >> kBlockShift][i & kBlockMask]; }
        const op& at(std::size_t i) const {
            return blocks[i >> kBlockShift][i & kBlockMask];
        }
        std::size_t size() const { return count - head; }
    };

    std::map<std::uint64_t, chain> chains_;
    std::size_t size_ = 0;
    // The chain the last insert or lookup touched: recording is
    // dominated by runs from one actor (local mutations, a
    // peer's batch), so the map walk is usually skippable.
    std::uint64_t last_actor_ = 0;
    chain* last_chain_ = nullptr;

    chain* chain_for(std::uint64_t actor) {
        if (last_chain_ != nullptr && actor == last_actor_)
            return last_chain_;
        const auto it = chains_.find(actor);
        if (it == chains_.end()) return nullptr;
        last_actor_ = actor;
        last_chain_ = &it->second;
        return last_chain_;
    }

    const chain* chain_for(std::uint64_t actor) const {
        const auto it = chains_.find(actor);
        return it == chains_.end() ? nullptr : &it->second;
    }

    // Index of the first op with lamport >= the given one, in
    // [head, count).
    static std::size_t lower_index(const chain& c, std::uint64_t lamport) {
        std::size_t lo = c.head;
        std::size_t hi = c.count;
        while (lo < hi) {
            const std::size_t mid = lo + (hi - lo) / 2;
            if (c.at(mid).id.lamport < lamport) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        return lo;
    }

    static const op* search(const chain& c, std::uint64_t lamport) {
        const std::size_t i = lower_index(c, lamport);
        return i < c.count && c.at(i).id.lamport == lamport ? &c.at(i)
                                                            : nullptr;
    }

    void append(chain& c, op&& o) {
        if (c.count == c.blocks.size() * kBlockOps)
            c.blocks.push_back(std::make_unique<op[]>(kBlockOps));
        c.at(c.count) = std::move(o);
        ++c.count;
    }

    // Physically drop whole pruned blocks once the prefix spans
    // at least one block and half the chain.
    void drop_prefix(chain& c) {
        const std::size_t whole = c.head >> kBlockShift;
        if (whole == 0 || c.head * 2 < c.count) return;
        c.blocks.erase(c.blocks.begin(),
                       c.blocks.begin() + static_cast<std::ptrdiff_t>(whole));
        c.head -= whole * kBlockOps;
        c.count -= whole * kBlockOps;
    }

public:
    std::size_t size() const noexcept { return size_; }
    bool empty() const noexcept { return size_ == 0; }

    const op* find(op_id id) const {
        const chain* c = chain_for(id.actor);
        return c == nullptr ? nullptr : search(*c, id.lamport);
    }

    op* find_mut(op_id id) {
        chain* c = chain_for(id.actor);
        if (c == nullptr) return nullptr;
        const std::size_t i = lower_index(*c, id.lamport);
        return i < c->count && c->at(i).id.lamport == id.lamport ? &c->at(i)
                                                                 : nullptr;
    }

    bool contains(op_id id) const { return find(id) != nullptr; }

    // Record an applied op. The caller guarantees the id is not
    // already present (ingest dedups before applying).
    void insert(op&& o) {
        chain* c = chain_for(o.id.actor);
        if (c == nullptr) {
            c = &chains_[o.id.actor];
            last_actor_ = o.id.actor;
            last_chain_ = c;
        }
        if (c->count == 0 || o.id.lamport > c->at(c->count - 1).id.lamport) {
            append(*c, std::move(o));
        } else {
            // Out-of-order apply (legacy or repair replay): open
            // a slot at the sorted position, shifting the tail.
            const std::size_t pos = lower_index(*c, o.id.lamport);
            append(*c, op{});
            for (std::size_t i = c->count - 1; i > pos; --i)
                c->at(i) = std::move(c->at(i - 1));
            c->at(pos) = std::move(o);
        }
        ++size_;
    }

    // Visit every op in op-id order (lamport, then actor): the
    // order save() writes, which makes two replicas' saved
    // bytes identical.
    template <class F>
    void for_each(F&& f) const {
        struct cursor {
            const chain* c;
            std::size_t pos;
        };
        std::vector<cursor> cs;
        cs.reserve(chains_.size());
        for (const auto& [actor, c] : chains_) {
            (void)actor;
            if (c.head < c.count) cs.push_back({&c, c.head});
        }
        if (cs.size() == 1) {
            const chain& c = *cs[0].c;
            for (std::size_t i = c.head; i < c.count; ++i) f(c.at(i));
            return;
        }
        // K-way merge over the chains by current op id.
        const auto later = [&cs](std::size_t a, std::size_t b) {
            return cs[b].c->at(cs[b].pos).id < cs[a].c->at(cs[a].pos).id;
        };
        std::priority_queue<std::size_t, std::vector<std::size_t>,
                            decltype(later)>
            heap(later);
        for (std::size_t i = 0; i < cs.size(); ++i) heap.push(i);
        while (!heap.empty()) {
            const std::size_t i = heap.top();
            heap.pop();
            cursor& cur = cs[i];
            f(cur.c->at(cur.pos));
            if (++cur.pos < cur.c->count) heap.push(i);
        }
    }

    // Visit one actor's ops in ascending Lamport order.
    template <class F>
    void for_actor(std::uint64_t actor, F&& f) const {
        const chain* c = chain_for(actor);
        if (c == nullptr) return;
        for (std::size_t i = c->head; i < c->count; ++i) f(c->at(i));
    }

    // Drop every op the predicate accepts.
    template <class F>
    void erase_if(F&& pred) {
        for (auto& [actor, c] : chains_) {
            (void)actor;
            std::size_t write = c.head;
            for (std::size_t i = c.head; i < c.count; ++i) {
                if (pred(c.at(i))) {
                    --size_;
                } else {
                    if (write != i) c.at(write) = std::move(c.at(i));
                    ++write;
                }
            }
            c.count = write;
            drop_prefix(c);
        }
    }

    // Move every op the predicate accepts into out (per-actor
    // order; callers that need op-id order sort). The moved
    // ops leave the log.
    template <class F>
    void extract_if(F&& pred, std::vector<op>& out) {
        for (auto& [actor, c] : chains_) {
            (void)actor;
            std::size_t write = c.head;
            for (std::size_t i = c.head; i < c.count; ++i) {
                if (pred(c.at(i))) {
                    out.push_back(std::move(c.at(i)));
                    --size_;
                } else {
                    if (write != i) c.at(write) = std::move(c.at(i));
                    ++write;
                }
            }
            c.count = write;
            drop_prefix(c);
        }
    }

    void clear() {
        chains_.clear();
        size_ = 0;
        last_chain_ = nullptr;
    }
};

}  // namespace crdt::detail
