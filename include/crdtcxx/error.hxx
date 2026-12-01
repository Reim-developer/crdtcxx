#pragma once

#include <system_error>

namespace crdt {

// Error codes returned by every fallible crdt::doc method. A default
// constructed std::error_code (value 0) means success.
enum class errc {
    ok = 0,
    invalid_argument = 1,  // bad path, bad index, wrong value kind
    not_found = 2,         // path does not resolve in the visible tree
    type_mismatch = 3,     // operation on a node of the wrong kind
    bad_data = 4,          // malformed serialized bytes
    no_memory = 5,         // allocation failure
    internal_error = 6,    // unexpected internal failure (a bug)
    transaction_open = 7,  // a transaction is already open on this doc
    needs_snapshot = 8,    // save_incremental cannot serve this peer:
                           // its state vector is behind the pruned
                           // frontier — send a snapshot instead
    nothing_to_undo = 9,   // undo() with an empty undo stack
    nothing_to_redo = 10,  // redo() with an empty redo stack
};

const std::error_category& error_category() noexcept;
std::error_code make_error_code(errc e) noexcept;

}  // namespace crdt

namespace std {
template <>
struct is_error_code_enum<crdt::errc> : true_type {};
}  // namespace std
