#pragma once

#include <crdtcxx/doc.hxx>

#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace crdt {

// A doc that is safe to share between threads.
//
// crdt::doc is single-threaded: concurrent calls on one doc
// race. sync_doc wraps a doc with a mutex and locks it for
// every call, so any mix of threads may mutate, read, sync,
// and snapshot one shared doc. Methods mirror doc's and keep
// its error_code convention; the lock is the only difference.
//
// A sync_transaction holds the lock from begin_transaction()
// until it commits or is destroyed, so its staged ops apply
// against a state no other thread is changing. Other threads
// block meanwhile — keep transactions short.
//
// The mutex is not recursive: a call made while with_lock()
// holds the lock deadlocks. with_lock exists for compound
// operations that must be atomic (read-modify-write against
// the raw doc); inside it, use the doc it hands you, not this
// sync_doc's methods.

class sync_tx_chain;

class sync_transaction {
public:
    sync_transaction(transaction tx, std::unique_lock<std::mutex> lock)
        : tx_(std::move(tx)), lock_(std::move(lock)) {}

    sync_transaction(const sync_transaction&) = delete;
    sync_transaction& operator=(const sync_transaction&) = delete;
    sync_transaction(sync_transaction&&) = default;
    sync_transaction& operator=(sync_transaction&&) = default;

    [[nodiscard]] sync_tx_chain put(const path& parent, const std::string& key,
                        const value& scalar);
#ifndef CRDTCXX_NO_COUNTER
    [[nodiscard]] sync_tx_chain put_counter(const path& parent,
                                const std::string& key);
#endif
    [[nodiscard]] sync_tx_chain make_map(const path& parent, const std::string& key);
    [[nodiscard]] sync_tx_chain make_list(const path& parent, const std::string& key);
#ifndef CRDTCXX_NO_TEXT
    [[nodiscard]] sync_tx_chain make_text(const path& parent, const std::string& key);
#endif
    [[nodiscard]] sync_tx_chain insert(const path& parent, std::size_t index,
                           const value& scalar);
#ifndef CRDTCXX_NO_COUNTER
    [[nodiscard]] sync_tx_chain insert_counter(const path& parent, std::size_t index);
#endif
    [[nodiscard]] sync_tx_chain make_map_at(const path& parent, std::size_t index);
    [[nodiscard]] sync_tx_chain make_list_at(const path& parent, std::size_t index);
#ifndef CRDTCXX_NO_TEXT
    [[nodiscard]] sync_tx_chain make_text_at(const path& parent, std::size_t index);
#endif
    [[nodiscard]] sync_tx_chain move(const path& list, std::size_t from,
                                       std::size_t to);
    [[nodiscard]] sync_tx_chain remove(const path& target);
#ifndef CRDTCXX_NO_COUNTER
    [[nodiscard]] sync_tx_chain increment(const path& target, std::int64_t delta);
#endif
#ifndef CRDTCXX_NO_TEXT
    [[nodiscard]] sync_tx_chain insert_text(const path& target, std::size_t index,
                                std::string_view text);
#endif
#ifndef CRDTCXX_NO_TEXT
    [[nodiscard]] sync_tx_chain delete_text(const path& target, std::size_t index,
                                std::size_t length);
#endif
    // Commit, then release the lock. Either way the transaction
    // is closed afterwards, as with transaction::commit.
    [[nodiscard]] std::error_code commit() {
        std::error_code ec = tx_.commit();
        lock_.unlock();
        return ec;
    }

private:
    transaction tx_;
    std::unique_lock<std::mutex> lock_;
    friend class sync_tx_chain;
};

// The return of a sync_transaction staging call; the
// sync_doc counterpart of tx_chain, with the same
// conversion behavior. commit() commits and releases the
// sync_transaction's lock.
class sync_tx_chain {
public:
    sync_tx_chain put(const path& parent, const std::string& key,
                      const value& scalar) {
        return tx_->put(parent, key, scalar);
    }
#ifndef CRDTCXX_NO_COUNTER
    sync_tx_chain put_counter(const path& parent,
                              const std::string& key) {
        return tx_->put_counter(parent, key);
    }
#endif
    sync_tx_chain make_map(const path& parent, const std::string& key) {
        return tx_->make_map(parent, key);
    }
    sync_tx_chain make_list(const path& parent, const std::string& key) {
        return tx_->make_list(parent, key);
    }
#ifndef CRDTCXX_NO_TEXT
    sync_tx_chain make_text(const path& parent, const std::string& key) {
        return tx_->make_text(parent, key);
    }
#endif
    sync_tx_chain insert(const path& parent, std::size_t index,
                         const value& scalar) {
        return tx_->insert(parent, index, scalar);
    }
#ifndef CRDTCXX_NO_COUNTER
    sync_tx_chain insert_counter(const path& parent, std::size_t index) {
        return tx_->insert_counter(parent, index);
    }
#endif
    sync_tx_chain make_map_at(const path& parent, std::size_t index) {
        return tx_->make_map_at(parent, index);
    }
    sync_tx_chain make_list_at(const path& parent, std::size_t index) {
        return tx_->make_list_at(parent, index);
    }
#ifndef CRDTCXX_NO_TEXT
    sync_tx_chain make_text_at(const path& parent, std::size_t index) {
        return tx_->make_text_at(parent, index);
    }
#endif
    sync_tx_chain move(const path& list, std::size_t from,
                       std::size_t to) {
        return tx_->move(list, from, to);
    }
    sync_tx_chain remove(const path& target) {
        return tx_->remove(target);
    }
#ifndef CRDTCXX_NO_COUNTER
    sync_tx_chain increment(const path& target, std::int64_t delta) {
        return tx_->increment(target, delta);
    }
#endif
#ifndef CRDTCXX_NO_TEXT
    sync_tx_chain insert_text(const path& target, std::size_t index,
                              std::string_view text) {
        return tx_->insert_text(target, index, text);
    }
#endif
#ifndef CRDTCXX_NO_TEXT
    sync_tx_chain delete_text(const path& target, std::size_t index,
                              std::size_t length) {
        return tx_->delete_text(target, index, length);
    }
#endif

    [[nodiscard]] std::error_code commit() { return tx_->commit(); }

    std::error_code error() const noexcept { return ec_; }
    operator std::error_code() const noexcept { return ec_; }
    explicit operator bool() const noexcept {
        return static_cast<bool>(ec_);
    }

private:
    sync_transaction* tx_;
    std::error_code ec_;
    sync_tx_chain(sync_transaction& tx, std::error_code ec) noexcept
        : tx_(&tx), ec_(ec) {}
    friend class sync_transaction;
};

inline sync_tx_chain sync_transaction::put(const path& parent, const std::string& key,
                        const value& scalar) {
    return sync_tx_chain(*this, tx_.put(parent, key, scalar));
}
#ifndef CRDTCXX_NO_COUNTER
inline sync_tx_chain sync_transaction::put_counter(const path& parent,
                                const std::string& key) {
    return sync_tx_chain(*this, tx_.put_counter(parent, key));
}
#endif
inline sync_tx_chain sync_transaction::make_map(const path& parent, const std::string& key) {
    return sync_tx_chain(*this, tx_.make_map(parent, key));
}
inline sync_tx_chain sync_transaction::make_list(const path& parent, const std::string& key) {
    return sync_tx_chain(*this, tx_.make_list(parent, key));
}
#ifndef CRDTCXX_NO_TEXT
inline sync_tx_chain sync_transaction::make_text(const path& parent, const std::string& key) {
    return sync_tx_chain(*this, tx_.make_text(parent, key));
}
#endif
inline sync_tx_chain sync_transaction::insert(const path& parent, std::size_t index,
                           const value& scalar) {
    return sync_tx_chain(*this, tx_.insert(parent, index, scalar));
}
#ifndef CRDTCXX_NO_COUNTER
inline sync_tx_chain sync_transaction::insert_counter(const path& parent, std::size_t index) {
    return sync_tx_chain(*this, tx_.insert_counter(parent, index));
}
#endif
inline sync_tx_chain sync_transaction::make_map_at(const path& parent, std::size_t index) {
    return sync_tx_chain(*this, tx_.make_map_at(parent, index));
}
inline sync_tx_chain sync_transaction::make_list_at(const path& parent, std::size_t index) {
    return sync_tx_chain(*this, tx_.make_list_at(parent, index));
}
#ifndef CRDTCXX_NO_TEXT
inline sync_tx_chain sync_transaction::make_text_at(const path& parent, std::size_t index) {
    return sync_tx_chain(*this, tx_.make_text_at(parent, index));
}
#endif
inline sync_tx_chain sync_transaction::move(const path& list, std::size_t from,
                                       std::size_t to) {
    return sync_tx_chain(*this, tx_.move(list, from, to));
}
#ifndef CRDTCXX_NO_COUNTER
inline sync_tx_chain sync_transaction::increment(const path& target, std::int64_t delta) {
    return sync_tx_chain(*this, tx_.increment(target, delta));
}
#endif
#ifndef CRDTCXX_NO_TEXT
inline sync_tx_chain sync_transaction::insert_text(const path& target, std::size_t index,
                                std::string_view text) {
    return sync_tx_chain(*this, tx_.insert_text(target, index, text));
}
#endif
#ifndef CRDTCXX_NO_TEXT
inline sync_tx_chain sync_transaction::delete_text(const path& target, std::size_t index,
                                std::size_t length) {
    return sync_tx_chain(*this, tx_.delete_text(target, index, length));
}
#endif
inline sync_tx_chain sync_transaction::remove(const path& target) {
    return sync_tx_chain(*this, tx_.remove(target));
}

template <class Alloc = std::allocator<std::byte>>
class basic_sync_doc {
public:
    using allocator_type = Alloc;

    basic_sync_doc() = default;
    explicit basic_sync_doc(std::uint64_t actor_id) : doc_(actor_id) {}
    explicit basic_sync_doc(const Alloc& alloc) : doc_(alloc) {}
    basic_sync_doc(std::uint64_t actor_id, const Alloc& alloc)
        : doc_(actor_id, alloc) {}
    explicit basic_sync_doc(basic_doc<Alloc>&& d)
        : doc_(std::move(d)) {}

    basic_sync_doc(const basic_sync_doc&) = delete;
    basic_sync_doc& operator=(const basic_sync_doc&) = delete;
    basic_sync_doc(basic_sync_doc&& other) {
        // The source must not be in use concurrently with a
        // move; locking it here only orders against calls that
        // already hold its lock.
        std::lock_guard<std::mutex> guard(other.mutex_);
        doc_ = std::move(other.doc_);
    }
    basic_sync_doc& operator=(basic_sync_doc&& other) {
        if (this != &other) {
            std::scoped_lock guard(mutex_, other.mutex_);
            doc_ = std::move(other.doc_);
        }
        return *this;
    }

    std::uint64_t actor_id() const noexcept { return doc_.actor_id(); }
    std::uint64_t clock() const {
        std::lock_guard<std::mutex> guard(mutex_);
        return doc_.clock();
    }
    std::size_t op_count() const {
        std::lock_guard<std::mutex> guard(mutex_);
        return doc_.op_count();
    }
    std::size_t pending_count() const {
        std::lock_guard<std::mutex> guard(mutex_);
        return doc_.pending_count();
    }

    [[nodiscard]] std::error_code put(const path& parent, const std::string& key,
                        const value& scalar) {
        std::lock_guard<std::mutex> guard(mutex_);
        return doc_.put(parent, key, scalar);
    }
#ifndef CRDTCXX_NO_COUNTER
    [[nodiscard]] std::error_code put_counter(const path& parent,
                                const std::string& key) {
        std::lock_guard<std::mutex> guard(mutex_);
        return doc_.put_counter(parent, key);
    }
#endif
    [[nodiscard]] std::error_code make_map(const path& parent, const std::string& key) {
        std::lock_guard<std::mutex> guard(mutex_);
        return doc_.make_map(parent, key);
    }
    [[nodiscard]] std::error_code make_list(const path& parent, const std::string& key) {
        std::lock_guard<std::mutex> guard(mutex_);
        return doc_.make_list(parent, key);
    }
    [[nodiscard]] std::error_code insert(const path& parent, std::size_t index,
                           const value& scalar) {
        std::lock_guard<std::mutex> guard(mutex_);
        return doc_.insert(parent, index, scalar);
    }
#ifndef CRDTCXX_NO_COUNTER
    [[nodiscard]] std::error_code insert_counter(const path& parent, std::size_t index) {
        std::lock_guard<std::mutex> guard(mutex_);
        return doc_.insert_counter(parent, index);
    }
#endif
    [[nodiscard]] std::error_code make_map_at(const path& parent, std::size_t index) {
        std::lock_guard<std::mutex> guard(mutex_);
        return doc_.make_map_at(parent, index);
    }
    [[nodiscard]] std::error_code make_list_at(const path& parent, std::size_t index) {
        std::lock_guard<std::mutex> guard(mutex_);
        return doc_.make_list_at(parent, index);
    }
    [[nodiscard]] std::error_code move(const path& list, std::size_t from,
                                       std::size_t to) {
        std::lock_guard<std::mutex> guard(mutex_);
        return doc_.move(list, from, to);
    }
    [[nodiscard]] std::error_code remove(const path& target) {
        std::lock_guard<std::mutex> guard(mutex_);
        return doc_.remove(target);
    }
#ifndef CRDTCXX_NO_COUNTER
    [[nodiscard]] std::error_code increment(const path& target, std::int64_t delta) {
        std::lock_guard<std::mutex> guard(mutex_);
        return doc_.increment(target, delta);
    }
#endif
#ifndef CRDTCXX_NO_TEXT
    [[nodiscard]] std::error_code make_text(const path& parent, const std::string& key) {
        std::lock_guard<std::mutex> guard(mutex_);
        return doc_.make_text(parent, key);
    }
#endif
#ifndef CRDTCXX_NO_TEXT
    [[nodiscard]] std::error_code make_text_at(const path& parent, std::size_t index) {
        std::lock_guard<std::mutex> guard(mutex_);
        return doc_.make_text_at(parent, index);
    }
#endif
#ifndef CRDTCXX_NO_TEXT
    [[nodiscard]] std::error_code insert_text(const path& target, std::size_t index,
                                std::string_view text) {
        std::lock_guard<std::mutex> guard(mutex_);
        return doc_.insert_text(target, index, text);
    }
#endif
#ifndef CRDTCXX_NO_TEXT
    [[nodiscard]] std::error_code delete_text(const path& target, std::size_t index,
                                std::size_t length) {
        std::lock_guard<std::mutex> guard(mutex_);
        return doc_.delete_text(target, index, length);
    }
#endif

    [[nodiscard]] std::error_code get(const path& target, value& out) const {
        std::lock_guard<std::mutex> guard(mutex_);
        return doc_.get(target, out);
    }
    [[nodiscard]] std::error_code dump(std::string& out) const {
        std::lock_guard<std::mutex> guard(mutex_);
        return doc_.dump(out);
    }

    // The returned transaction holds this doc's lock until it
    // commits or is destroyed.
    // A fluent builder over this doc's mutating methods
    // (see editor), locking per call.
    editor edit() { return editor(doc_.core_, &mutex_); }

    sync_transaction begin_transaction() {
        std::unique_lock<std::mutex> lock(mutex_);
        return sync_transaction(doc_.begin_transaction(), std::move(lock));
    }

    [[nodiscard]] std::error_code undo() {
        std::lock_guard<std::mutex> guard(mutex_);
        return doc_.undo();
    }
    [[nodiscard]] std::error_code redo() {
        std::lock_guard<std::mutex> guard(mutex_);
        return doc_.redo();
    }
    bool can_undo() const {
        std::lock_guard<std::mutex> guard(mutex_);
        return doc_.can_undo();
    }
    bool can_redo() const {
        std::lock_guard<std::mutex> guard(mutex_);
        return doc_.can_redo();
    }

    [[nodiscard]] std::error_code state_vector(
        crdt::state_vector& out) const {
        std::lock_guard<std::mutex> guard(mutex_);
        return doc_.state_vector(out);
    }
    [[nodiscard]] std::error_code save(
        std::vector<std::uint8_t>& out) const {
        std::lock_guard<std::mutex> guard(mutex_);
        return doc_.save(out);
    }
    [[nodiscard]] std::error_code save_incremental(
        const crdt::state_vector& since,
        std::vector<std::uint8_t>& out) const {
        std::lock_guard<std::mutex> guard(mutex_);
        return doc_.save_incremental(since, out);
    }
    [[nodiscard]] std::error_code load(const std::uint8_t* data,
                                       std::size_t size) {
        std::lock_guard<std::mutex> guard(mutex_);
        return doc_.load(data, size);
    }
    [[nodiscard]] std::error_code load(
        const std::vector<std::uint8_t>& bytes) {
        std::lock_guard<std::mutex> guard(mutex_);
        return doc_.load(bytes);
    }
    [[nodiscard]] std::error_code snapshot(
        std::vector<std::uint8_t>& out) const {
        std::lock_guard<std::mutex> guard(mutex_);
        return doc_.snapshot(out);
    }
    [[nodiscard]] std::error_code load_snapshot(const std::uint8_t* data,
                                                std::size_t size) {
        std::lock_guard<std::mutex> guard(mutex_);
        return doc_.load_snapshot(data, size);
    }
    [[nodiscard]] std::error_code load_snapshot(
        const std::vector<std::uint8_t>& bytes) {
        std::lock_guard<std::mutex> guard(mutex_);
        return doc_.load_snapshot(bytes);
    }
    [[nodiscard]] std::error_code compact(
        const crdt::state_vector& stable_frontier) {
        std::lock_guard<std::mutex> guard(mutex_);
        return doc_.compact(stable_frontier);
    }
    [[nodiscard]] std::error_code take_patches(std::vector<patch>& out) {
        std::lock_guard<std::mutex> guard(mutex_);
        return doc_.take_patches(out);
    }

    // Run f(doc&) under the lock, for compound operations that
    // must be atomic. Inside f, use the doc it is handed;
    // calling this sync_doc's methods there deadlocks.
    template <typename F>
    decltype(auto) with_lock(F&& f) {
        std::lock_guard<std::mutex> guard(mutex_);
        return f(doc_);
    }
    template <typename F>
    decltype(auto) with_lock(F&& f) const {
        std::lock_guard<std::mutex> guard(mutex_);
        return f(doc_);
    }

    allocator_type get_allocator() const {
        return doc_.get_allocator();
    }

private:
    basic_doc<Alloc> doc_;
    mutable std::mutex mutex_;

    friend class sync_session;
};

// The default-allocator sync doc.
using sync_doc = basic_sync_doc<>;

}  // namespace crdt
