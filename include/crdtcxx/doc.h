#pragma once

#include "crdtcxx/error.h"
#include "crdtcxx/version.h"

#include <cstddef>
#include <cstdint>
#include <memory>

namespace crdt {

// A CRDT document: a JSON-like tree (maps, ordered lists, scalars,
// counters) replicated by an op log. All replicas that have applied the
// same set of ops hold the same visible state, regardless of the order
// the ops arrived in.
//
// The library is single-threaded: the caller synchronizes access. It
// does no I/O and no networking; sync is byte buffers in, byte buffers
// out (see save/load/save_incremental).
//
// No crdt::doc method throws. Fallible methods return std::error_code
// (default-constructed means success). `value` and `path` are plain
// value types with standard allocation behavior.
class doc {
public:
    // Random actor id (never 0). Actor ids must be unique per doc
    // instance; two live docs sharing an actor id will corrupt each
    // other's counter state.
    doc();
    // Deterministic actor id, for tests. The caller owns uniqueness.
    explicit doc(std::uint64_t actor_id);

    doc(const doc&) = delete;
    doc& operator=(const doc&) = delete;
    doc(doc&&) noexcept;
    doc& operator=(doc&&) noexcept;
    ~doc();

    std::uint64_t actor_id() const noexcept;
    // Current Lamport clock: >= every lamport in the op log.
    std::uint64_t clock() const noexcept;
    // Number of applied ops in the log.
    std::size_t op_count() const noexcept;
    // Ops received but not yet applicable (a dependency is missing).
    // They are retried on every load().
    std::size_t pending_count() const noexcept;

private:
    struct impl;
    std::unique_ptr<impl> impl_;
};

}  // namespace crdt
