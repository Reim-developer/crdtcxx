#pragma once

// Internal open-addressing hash tables (src/*.cxx only): flat_map and
// flat_set. std::unordered_map/std::unordered_set allocate one node per
// element and chase pointers on every probe; on the mutation path
// (MapPutNew: ~40% of time in unordered_map::operator[] + ~14% in
// rehash, profiled 2026-11-30) that is the bottleneck. These tables
// store entries inline in one array, probe linearly, and never
// allocate per element — only the array itself grows (doubling).
//
// The tables do NOT support erase: none of the tables that use them
// erases (map entries are flagged removed, list elements are
// tombstoned, counter slots and nodes live for the doc's lifetime).
// Iteration order is unspecified and must never leak into output:
// snapshot() builds a std::map (sorted by key) and counter_value()
// sums slot totals exactly (order-independent by design).
//
// Pointer stability: rehash MOVES values. Tables whose values are
// pointed into from elsewhere must store pointers, not the values
// themselves (list elements live in the arena and are referenced by
// flat_map<op_id, list_element*>; see doc.cxx). References into a
// table are valid only until the next insert into that table — every
// call site holds them across no insert.
//
// Storage: slots live in raw storage (operator new), NOT in a
// std::vector<value_type> — a vector would value-initialize every
// slot on every grow (and destroy every slot, occupied or not, on
// teardown), which costs O(capacity) per grow for types like
// std::string. Only occupied slots are ever constructed or
// destroyed here.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <new>
#include <utility>
#include <vector>

namespace crdt::detail {

template <typename Key, typename Value, typename Hash = std::hash<Key>>
class flat_map {
public:
    using key_type = Key;
    using mapped_type = Value;
    using value_type = std::pair<Key, Value>;

    flat_map() = default;
    flat_map(const flat_map&) = delete;
    flat_map& operator=(const flat_map&) = delete;
    flat_map(flat_map&& o) noexcept
        : ctrl_(std::move(o.ctrl_)),
          slots_(o.slots_),
          cap_(o.cap_),
          count_(o.count_) {
        o.slots_ = nullptr;
        o.cap_ = 0;
        o.count_ = 0;
    }
    flat_map& operator=(flat_map&& o) noexcept {
        if (this != &o) {
            destroy_all();
            ::operator delete(slots_);
            ctrl_ = std::move(o.ctrl_);
            slots_ = o.slots_;
            cap_ = o.cap_;
            count_ = o.count_;
            o.slots_ = nullptr;
            o.cap_ = 0;
            o.count_ = 0;
        }
        return *this;
    }
    ~flat_map() {
        destroy_all();
        ::operator delete(slots_);
    }

    std::size_t size() const noexcept { return count_; }
    bool empty() const noexcept { return count_ == 0; }
    std::size_t capacity() const noexcept { return cap_; }

    // Pointer to the mapped value, or nullptr when absent.
    Value* find(const Key& key) noexcept {
        if (cap_ == 0) return nullptr;
        const std::size_t i = probe(key);
        return ctrl_[i] != 0 ? &slots_[i].second : nullptr;
    }
    const Value* find(const Key& key) const noexcept {
        if (cap_ == 0) return nullptr;
        const std::size_t i = probe(key);
        return ctrl_[i] != 0 ? &slots_[i].second : nullptr;
    }

    // find() with the key's hash supplied by the caller (it must
    // equal Hash{}(key)): path resolution carries precomputed
    // segment hashes, so the string is hashed once when the path
    // is built, not once per lookup.
    const Value* find_hashed(const Key& key, std::size_t hash) const noexcept {
        if (cap_ == 0) return nullptr;
        const std::size_t i = probe_hashed(key, hash);
        return ctrl_[i] != 0 ? &slots_[i].second : nullptr;
    }
    Value* find_hashed(const Key& key, std::size_t hash) noexcept {
        if (cap_ == 0) return nullptr;
        const std::size_t i = probe_hashed(key, hash);
        return ctrl_[i] != 0 ? &slots_[i].second : nullptr;
    }

    // Insert-or-assign (upsert): returns a pointer to the stored value.
    Value* insert(Key key, Value value) {
        maybe_grow();
        const std::size_t i = probe(key);
        if (ctrl_[i] == 0) {
            ctrl_[i] = 1;
            new (&slots_[i]) value_type(std::move(key), std::move(value));
            ++count_;
        } else {
            slots_[i].second = std::move(value);
        }
        return &slots_[i].second;
    }

    // Insert only when absent: returns the stored value and whether
    // this call inserted it.
    std::pair<Value*, bool> try_insert(Key key, Value value) {
        maybe_grow();
        const std::size_t i = probe(key);
        if (ctrl_[i] != 0) return {&slots_[i].second, false};
        ctrl_[i] = 1;
        new (&slots_[i]) value_type(std::move(key), std::move(value));
        ++count_;
        return {&slots_[i].second, true};
    }

    // Access-or-insert-default. The returned reference is valid only
    // until the next insert into this table (see the header comment).
    Value& operator[](const Key& key) {
        maybe_grow();
        const std::size_t i = probe(key);
        if (ctrl_[i] == 0) {
            ctrl_[i] = 1;
            new (&slots_[i]) value_type(key, Value{});
            ++count_;
        }
        return slots_[i].second;
    }

    // Precondition: the key is present.
    Value& at(const Key& key) { return *find(key); }
    const Value& at(const Key& key) const { return *find(key); }

    // Grow so that `n` elements fit without another rehash.
    void reserve(std::size_t n) {
        while (cap_ * 7 / 10 < n) grow();
    }

    // Drop every entry, keeping the capacity (like vector::clear).
    // Occupied slots are destroyed; the table stays usable.
    void clear() noexcept {
        destroy_all();
        std::fill(ctrl_.begin(), ctrl_.end(), std::uint8_t{0});
        count_ = 0;
    }

    // Iteration over occupied (key, value) pairs, unspecified order.
    class iterator {
    public:
        using value_type = typename flat_map::value_type;
        iterator() = default;
        value_type& operator*() const noexcept { return owner_->slots_[index_]; }
        value_type* operator->() const noexcept { return &owner_->slots_[index_]; }
        iterator& operator++() noexcept {
            do {
                ++index_;
            } while (index_ < owner_->cap_ && owner_->ctrl_[index_] == 0);
            return *this;
        }
        bool operator==(const iterator& o) const noexcept {
            return owner_ == o.owner_ && index_ == o.index_;
        }
        bool operator!=(const iterator& o) const noexcept { return !(*this == o); }

    private:
        friend class flat_map;
        iterator(flat_map* owner, std::size_t index) : owner_(owner), index_(index) {}
        flat_map* owner_ = nullptr;
        std::size_t index_ = 0;
    };

    class const_iterator {
    public:
        using value_type = const typename flat_map::value_type;
        const_iterator() = default;
        const value_type& operator*() const noexcept { return owner_->slots_[index_]; }
        const value_type* operator->() const noexcept { return &owner_->slots_[index_]; }
        const_iterator& operator++() noexcept {
            do {
                ++index_;
            } while (index_ < owner_->cap_ && owner_->ctrl_[index_] == 0);
            return *this;
        }
        bool operator==(const const_iterator& o) const noexcept {
            return owner_ == o.owner_ && index_ == o.index_;
        }
        bool operator!=(const const_iterator& o) const noexcept { return !(*this == o); }

    private:
        friend class flat_map;
        const_iterator(const flat_map* owner, std::size_t index)
            : owner_(owner), index_(index) {}
        const flat_map* owner_ = nullptr;
        std::size_t index_ = 0;
    };

    iterator begin() noexcept { return iterator(this, first_occupied(0)); }
    iterator end() noexcept { return iterator(this, cap_); }
    const_iterator begin() const noexcept {
        return const_iterator(this, first_occupied(0));
    }
    const_iterator end() const noexcept { return const_iterator(this, cap_); }

private:
    // Max load factor 7/10: linear probing degrades past that, and
    // the tables here are small enough that the slack is cheap.
    void maybe_grow() {
        if (cap_ == 0 || (count_ + 1) * 10 > cap_ * 7) grow();
    }

    void grow() {
        const std::size_t next = cap_ == 0 ? 8 : cap_ * 2;
        auto* next_slots = static_cast<value_type*>(
            ::operator new(next * sizeof(value_type)));
        std::vector<std::uint8_t> next_ctrl(next, 0);
        for (std::size_t i = 0; i < cap_; ++i) {
            if (ctrl_[i] == 0) continue;
            std::size_t at =
                static_cast<std::size_t>(Hash{}(slots_[i].first)) & (next - 1);
            while (next_ctrl[at] != 0) at = (at + 1) & (next - 1);
            next_ctrl[at] = 1;
            new (&next_slots[at]) value_type(std::move(slots_[i]));
            slots_[i].~value_type();
        }
        ::operator delete(slots_);
        ctrl_ = std::move(next_ctrl);
        slots_ = next_slots;
        cap_ = next;
    }

    // Index of the key, or of the first empty slot when absent.
    // Precondition: the table is non-empty.
    std::size_t probe(const Key& key) const noexcept {
        return probe_hashed(key, static_cast<std::size_t>(Hash{}(key)));
    }

    std::size_t probe_hashed(const Key& key, std::size_t hash) const noexcept {
        std::size_t i = hash & (cap_ - 1);
        while (true) {
            if (ctrl_[i] == 0) return i;
            if (slots_[i].first == key) return i;
            i = (i + 1) & (cap_ - 1);
        }
    }

    std::size_t first_occupied(std::size_t from) const noexcept {
        while (from < cap_ && ctrl_[from] == 0) ++from;
        return from;
    }

    void destroy_all() noexcept {
        for (std::size_t i = 0; i < cap_; ++i)
            if (ctrl_[i] != 0) slots_[i].~value_type();
    }

    std::vector<std::uint8_t> ctrl_;  // 0 = empty, 1 = occupied
    value_type* slots_ = nullptr;     // raw storage, cap_ slots; only
                                      // occupied ones are constructed
    std::size_t cap_ = 0;
    std::size_t count_ = 0;
};

// A set on top of flat_map: membership only, no per-element allocation.
template <typename Key, typename Hash = std::hash<Key>>
class flat_set {
public:
    flat_set() = default;
    flat_set(const flat_set&) = delete;
    flat_set& operator=(const flat_set&) = delete;
    flat_set(flat_set&&) noexcept = default;
    flat_set& operator=(flat_set&&) noexcept = default;
    ~flat_set() = default;

    std::size_t size() const noexcept { return map_.size(); }
    bool empty() const noexcept { return map_.empty(); }
    bool contains(const Key& key) const noexcept {
        return map_.find(key) != nullptr;
    }
    // Returns true when the key was newly inserted.
    bool insert(const Key& key) {
        return map_.try_insert(key, std::uint8_t{0}).second;
    }
    void reserve(std::size_t n) { map_.reserve(n); }
    void clear() noexcept { map_.clear(); }
    // Visit every key (hash order; callers needing a stable
    // order sort afterwards).
    template <typename F>
    void for_each(F&& f) const {
        for (const auto& [key, v] : map_) {
            (void)v;
            f(key);
        }
    }

private:
    flat_map<Key, std::uint8_t, Hash> map_;
};

}  // namespace crdt::detail
