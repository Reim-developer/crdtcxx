#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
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
// binary search in the actor's chain — no per-op allocation,
// and iteration walks arrays instead of tree nodes.
class op_log {
    struct chain {
        std::vector<op> ops;
        // Logical start: ops below it were pruned. The prefix is
        // physically dropped once it dominates the vector.
        std::size_t head = 0;
    };

    std::map<std::uint64_t, chain> chains_;
    std::size_t size_ = 0;

    static const op* search(const chain& c, std::uint64_t lamport) {
        const op* begin = c.ops.data() + c.head;
        const op* end = c.ops.data() + c.ops.size();
        const op* it = std::lower_bound(
            begin, end, lamport,
            [](const op& o, std::uint64_t v) { return o.id.lamport < v; });
        return it != end && it->id.lamport == lamport ? it : nullptr;
    }

    static op* search(chain& c, std::uint64_t lamport) {
        return const_cast<op*>(search(static_cast<const chain&>(c), lamport));
    }

    void drop_prefix(chain& c) {
        if (c.head > 1024 && c.head * 2 > c.ops.size()) {
            c.ops.erase(c.ops.begin(),
                        c.ops.begin() + static_cast<std::ptrdiff_t>(c.head));
            c.head = 0;
        }
    }

public:
    std::size_t size() const noexcept { return size_; }
    bool empty() const noexcept { return size_ == 0; }

    const op* find(op_id id) const {
        const auto it = chains_.find(id.actor);
        return it == chains_.end() ? nullptr : search(it->second, id.lamport);
    }

    op* find_mut(op_id id) {
        const auto it = chains_.find(id.actor);
        return it == chains_.end() ? nullptr : search(it->second, id.lamport);
    }

    bool contains(op_id id) const { return find(id) != nullptr; }

    // Record an applied op. The caller guarantees the id is not
    // already present (ingest dedups before applying).
    void insert(op&& o) {
        chain& c = chains_[o.id.actor];
        if (c.ops.empty() || o.id.lamport > c.ops.back().id.lamport) {
            c.ops.push_back(std::move(o));
        } else {
            const auto pos = std::lower_bound(
                c.ops.begin() + static_cast<std::ptrdiff_t>(c.head),
                c.ops.end(), o.id.lamport,
                [](const op& x, std::uint64_t v) { return x.id.lamport < v; });
            c.ops.insert(pos, std::move(o));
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
            if (c.head < c.ops.size()) cs.push_back({&c, c.head});
        }
        if (cs.size() == 1) {
            const chain& c = *cs[0].c;
            for (std::size_t i = c.head; i < c.ops.size(); ++i) f(c.ops[i]);
            return;
        }
        // K-way merge over the chains by current op id.
        const auto later = [&cs](std::size_t a, std::size_t b) {
            return cs[b].c->ops[cs[b].pos].id < cs[a].c->ops[cs[a].pos].id;
        };
        std::priority_queue<std::size_t, std::vector<std::size_t>,
                            decltype(later)>
            heap(later);
        for (std::size_t i = 0; i < cs.size(); ++i) heap.push(i);
        while (!heap.empty()) {
            const std::size_t i = heap.top();
            heap.pop();
            cursor& cur = cs[i];
            f(cur.c->ops[cur.pos]);
            if (++cur.pos < cur.c->ops.size()) heap.push(i);
        }
    }

    // Visit one actor's ops in ascending Lamport order.
    template <class F>
    void for_actor(std::uint64_t actor, F&& f) const {
        const auto it = chains_.find(actor);
        if (it == chains_.end()) return;
        const chain& c = it->second;
        for (std::size_t i = c.head; i < c.ops.size(); ++i) f(c.ops[i]);
    }

    // Drop every op the predicate accepts.
    template <class F>
    void erase_if(F&& pred) {
        for (auto& [actor, c] : chains_) {
            (void)actor;
            const auto begin =
                c.ops.begin() + static_cast<std::ptrdiff_t>(c.head);
            const auto kept = std::remove_if(
                begin, c.ops.end(),
                [&pred](const op& o) { return pred(o); });
            size_ -= static_cast<std::size_t>(c.ops.end() - kept);
            c.ops.erase(kept, c.ops.end());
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
            for (std::size_t i = c.head; i < c.ops.size(); ++i) {
                if (pred(c.ops[i])) {
                    out.push_back(std::move(c.ops[i]));
                    --size_;
                } else {
                    if (write != i) c.ops[write] = std::move(c.ops[i]);
                    ++write;
                }
            }
            c.ops.resize(write);
            drop_prefix(c);
        }
    }

    void clear() {
        chains_.clear();
        size_ = 0;
    }
};

}  // namespace crdt::detail
