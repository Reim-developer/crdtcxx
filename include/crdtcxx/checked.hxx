#pragma once

#include <crdtcxx/doc.hxx>

#include <cstdint>
#include <map>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace crdt {

// Fail-fast layer over the error_code API.
//
// crdt::doc never throws: every fallible method returns a
// std::error_code. That suits code that must handle each failure
// where it happens — above all, code feeding the doc bytes from
// the network or disk, where bad_data is routine input, not a
// bug. It is a burden in code where a failure means the program
// is wrong: a mutation against a path the program itself built
// either works or the program has a bug, and threading an
// error_code through every call only to check it in one place
// is noise.
//
// This header is the opt-in alternative. must() turns an
// error_code into a thrown std::system_error; checked_doc wraps
// a doc so its methods return values directly and throw on
// failure. The core stays error_code-only; nothing here changes
// doc's behavior, and raw() hands back the wrapped doc for the
// calls that do need local handling (a load() of untrusted
// bytes, an undo() whose nothing_to_undo is expected).

// Throw std::system_error(ec) when ec is an error; do nothing
// on success.
inline void must(const std::error_code& ec) {
    if (ec) throw std::system_error(ec);
}

// Call f(args...), which returns a std::error_code, and throw
// std::system_error on failure. For doc methods whose result
// rides in an out parameter, use checked_doc below; checked_call
// is for the plain mutations and for wrapping calls of your own
// that follow the same convention.
template <typename F, typename... Args>
void checked_call(F&& f, Args&&... args) {
    must(f(std::forward<Args>(args)...));
}

// A transaction that throws instead of returning error codes.
// Staging methods return void; commit() throws on failure.
// Destroying an uncommitted checked_transaction discards it,
// exactly like transaction.
class checked_transaction {
public:
    explicit checked_transaction(transaction tx) : tx_(std::move(tx)) {}

    checked_transaction(const checked_transaction&) = delete;
    checked_transaction& operator=(const checked_transaction&) = delete;
    checked_transaction(checked_transaction&&) = default;
    checked_transaction& operator=(checked_transaction&&) = default;

    void put(const path& parent, const std::string& key,
             const value& scalar) {
        must(tx_.put(parent, key, scalar));
    }
    void put_counter(const path& parent, const std::string& key) {
        must(tx_.put_counter(parent, key));
    }
    void make_map(const path& parent, const std::string& key) {
        must(tx_.make_map(parent, key));
    }
    void make_list(const path& parent, const std::string& key) {
        must(tx_.make_list(parent, key));
    }
    void make_text(const path& parent, const std::string& key) {
        must(tx_.make_text(parent, key));
    }
    void insert(const path& parent, std::size_t index,
                const value& scalar) {
        must(tx_.insert(parent, index, scalar));
    }
    void insert_counter(const path& parent, std::size_t index) {
        must(tx_.insert_counter(parent, index));
    }
    void make_map_at(const path& parent, std::size_t index) {
        must(tx_.make_map_at(parent, index));
    }
    void make_list_at(const path& parent, std::size_t index) {
        must(tx_.make_list_at(parent, index));
    }
    void make_text_at(const path& parent, std::size_t index) {
        must(tx_.make_text_at(parent, index));
    }
    void move(const path& list, std::size_t from, std::size_t to) {
        must(tx_.move(list, from, to));
    }
    void remove(const path& target) { must(tx_.remove(target)); }
    void increment(const path& target, std::int64_t delta) {
        must(tx_.increment(target, delta));
    }
    void insert_text(const path& target, std::size_t index,
                     std::string_view text) {
        must(tx_.insert_text(target, index, text));
    }
    void delete_text(const path& target, std::size_t index,
                     std::size_t length) {
        must(tx_.delete_text(target, index, length));
    }
    void commit() { must(tx_.commit()); }

    // The wrapped transaction, for calls that need the
    // error_code itself.
    transaction& raw() noexcept { return tx_; }
    const transaction& raw() const noexcept { return tx_; }

private:
    transaction tx_;
};

// A doc that throws instead of returning error codes. Methods
// mirror doc's; reads return their result by value. undo() and
// redo() throw errc::nothing_to_undo / nothing_to_redo on an
// empty stack — check can_undo() / can_redo() first when an
// empty stack is expected rather than a bug.
template <class Alloc = std::allocator<std::byte>>
class basic_checked_doc {
public:
    using allocator_type = Alloc;

    basic_checked_doc() = default;
    explicit basic_checked_doc(std::uint64_t actor_id) : doc_(actor_id) {}
    explicit basic_checked_doc(const Alloc& alloc) : doc_(alloc) {}
    basic_checked_doc(std::uint64_t actor_id, const Alloc& alloc)
        : doc_(actor_id, alloc) {}
    explicit basic_checked_doc(basic_doc<Alloc>&& d)
        : doc_(std::move(d)) {}

    basic_checked_doc(const basic_checked_doc&) = delete;
    basic_checked_doc& operator=(const basic_checked_doc&) = delete;
    basic_checked_doc(basic_checked_doc&&) = default;
    basic_checked_doc& operator=(basic_checked_doc&&) = default;

    allocator_type get_allocator() const {
        return doc_.get_allocator();
    }

    std::uint64_t actor_id() const noexcept { return doc_.actor_id(); }
    std::uint64_t clock() const noexcept { return doc_.clock(); }
    std::size_t op_count() const noexcept { return doc_.op_count(); }
    std::size_t pending_count() const noexcept {
        return doc_.pending_count();
    }

    void put(const path& parent, const std::string& key,
             const value& scalar) {
        must(doc_.put(parent, key, scalar));
    }
    void put_counter(const path& parent, const std::string& key) {
        must(doc_.put_counter(parent, key));
    }
    void make_map(const path& parent, const std::string& key) {
        must(doc_.make_map(parent, key));
    }
    void make_list(const path& parent, const std::string& key) {
        must(doc_.make_list(parent, key));
    }
    void insert(const path& parent, std::size_t index,
                const value& scalar) {
        must(doc_.insert(parent, index, scalar));
    }
    void insert_counter(const path& parent, std::size_t index) {
        must(doc_.insert_counter(parent, index));
    }
    void make_map_at(const path& parent, std::size_t index) {
        must(doc_.make_map_at(parent, index));
    }
    void make_list_at(const path& parent, std::size_t index) {
        must(doc_.make_list_at(parent, index));
    }
    void move(const path& list, std::size_t from, std::size_t to) {
        must(doc_.move(list, from, to));
    }
    void remove(const path& target) { must(doc_.remove(target)); }
    void increment(const path& target, std::int64_t delta) {
        must(doc_.increment(target, delta));
    }
    void make_text(const path& parent, const std::string& key) {
        must(doc_.make_text(parent, key));
    }
    void make_text_at(const path& parent, std::size_t index) {
        must(doc_.make_text_at(parent, index));
    }
    void insert_text(const path& target, std::size_t index,
                     std::string_view text) {
        must(doc_.insert_text(target, index, text));
    }
    void delete_text(const path& target, std::size_t index,
                     std::size_t length) {
        must(doc_.delete_text(target, index, length));
    }

    value get(const path& target) const {
        value out;
        must(doc_.get(target, out));
        return out;
    }
    std::string dump() const {
        std::string out;
        must(doc_.dump(out));
        return out;
    }

    checked_transaction begin_transaction() {
        return checked_transaction(doc_.begin_transaction());
    }

    void undo() { must(doc_.undo()); }
    void redo() { must(doc_.redo()); }
    bool can_undo() const noexcept { return doc_.can_undo(); }
    bool can_redo() const noexcept { return doc_.can_redo(); }

    auto state_vector() const -> crdt::state_vector {
        crdt::state_vector out;
        must(doc_.state_vector(out));
        return out;
    }
    std::vector<std::uint8_t> save() const {
        std::vector<std::uint8_t> out;
        must(doc_.save(out));
        return out;
    }
    std::vector<std::uint8_t> save_incremental(
        const crdt::state_vector& since) const {
        std::vector<std::uint8_t> out;
        must(doc_.save_incremental(since, out));
        return out;
    }
    void load(const std::uint8_t* data, std::size_t size) {
        must(doc_.load(data, size));
    }
    void load(const std::vector<std::uint8_t>& bytes) {
        must(doc_.load(bytes));
    }

    std::vector<std::uint8_t> snapshot() const {
        std::vector<std::uint8_t> out;
        must(doc_.snapshot(out));
        return out;
    }
    void load_snapshot(const std::uint8_t* data, std::size_t size) {
        must(doc_.load_snapshot(data, size));
    }
    void load_snapshot(const std::vector<std::uint8_t>& bytes) {
        must(doc_.load_snapshot(bytes));
    }
    void compact(
        const crdt::state_vector& stable_frontier) {
        must(doc_.compact(stable_frontier));
    }

    std::vector<patch> take_patches() {
        std::vector<patch> out;
        must(doc_.take_patches(out));
        return out;
    }

    // The wrapped doc, for calls that need the error_code
    // itself — feeding it untrusted bytes, for instance.
    basic_doc<Alloc>& raw() noexcept { return doc_; }
    const basic_doc<Alloc>& raw() const noexcept { return doc_; }

private:
    basic_doc<Alloc> doc_;
};

// The default-allocator checked doc.
using checked_doc = basic_checked_doc<>;

}  // namespace crdt
