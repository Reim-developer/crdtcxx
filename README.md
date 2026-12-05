# crdtcxx

A C++20 CRDT / local-first sync engine. One document type, `crdt::doc`:
a JSON-like tree (maps, ordered lists, scalars, counters, and text
nodes whose characters merge individually) replicated by an op log.
Any two replicas that have applied the same set of ops hold the same
visible state, regardless of the order the ops arrived in. Mutations
can be staged in a `crdt::transaction` and applied as one atomic
group, locally and on every peer — a peer that has received only
part of a group observes nothing of it until every member arrives.
A doc can snapshot its applied state and compact its op log below
a frontier every peer has passed, so a long-lived log stops
growing; a peer behind the pruned frontier recovers from the
snapshot instead of the log. Ops are hash-chained per actor and
snapshots carry an integrity hash, so corrupted or forked byte
streams are detected rather than silently merged: equal state
vectors mean the same ops, and a forked peer is repaired by a
snapshot exchange.

The library is single-threaded, does no I/O and no networking. Sync is
byte buffers in, byte buffers out — you bring the transport.

## Quick start

```cpp
#include <crdtcxx/crdtcxx.hxx>
#include <cstdio>

int main() {
    crdt::doc d;
    if (d.put({}, "title", crdt::value{"Shopping"})) return 1;
    std::string out;
    if (d.dump(out)) return 1;
    std::printf("%s\n", out.c_str());  // {"title":"Shopping"}
}
```

Two peers sync by exchanging bytes: one saves, the other loads.
A `crdt::sync_session` drives that exchange to convergence for
you — state vectors, incremental updates, and the snapshot
fallback — over whatever transport moves the bytes. See
`examples/demo.cxx` for two peers editing concurrently and
syncing incrementally, and `examples/sync_session.cxx` for the
session loop.

Lists support a convergent `move` operation: elements carry
position claims that resolve concurrent moves last-writer-wins,
with a deterministic break for position cycles. Ephemeral
per-peer state (cursors, online flags) lives outside the doc in
`crdt::presence`: whole-table broadcasts with per-peer sequence
numbers and receiver-local expiry, over the same byte-buffer
transport.

Editing can be fluent: `doc.edit()` chains mutations in one
expression, stopping at the first error and reporting it from
`done()`; transaction staging chains into `commit()`. The doc
is allocator-templated (`basic_doc<Alloc>`, with `doc` as the
default-allocator alias), so its bulk storage can come from a
pool or arena you own. Builds can exclude the text or counter
subsystems (`CRDTCXX_NO_TEXT`, `CRDTCXX_NO_COUNTER`).

## Examples

One small example per feature, each self-contained with a header
comment saying what it shows:

- `examples/basic.cxx` — a document from a map, a list, scalars, and a counter
- `examples/counter.cxx` — a shared counter incremented from two docs
- `examples/list.cxx` — inserts, removes, and visible indices
- `examples/text.cxx` — collaborative text, concurrent inserts, delete
- `examples/transaction.cxx` — staging, atomic commit, discard on destroy
- `examples/patches.cxx` — observing visible changes with `take_patches()`
- `examples/sync.cxx` — full and incremental sync between two docs
- `examples/snapshot.cxx` — snapshots, compaction, and `needs_snapshot` recovery
- `examples/undo.cxx` — undo/redo round-trip, group undo, and the two-doc guard and identity cases
- `examples/todo.cxx` — two devices edit one list offline, then sync both ways
- `examples/checked.cxx` — the fail-fast checked_doc layer over the error_code core
- `examples/sync_doc.cxx` — one doc shared by several threads through sync_doc
- `examples/sync_session.cxx` — sessions drive two docs to convergence over an in-memory pipe
- `examples/paths.cxx` — addressing nodes with string and integer path segments
- `examples/move.cxx` — concurrent list moves, including a position cycle, converge
- `examples/presence.cxx` — ephemeral cursors over a loopback, expiry and leave
- `examples/fluent.cxx` — editor chains, poisoned transactions, checked chains
- `examples/allocator.cxx` — a doc whose bulk storage comes from a pool you own
- `examples/demo.cxx` — two peers edit one shared note concurrently, then sync

## Use in your project

Install crdtcxx and use its package config:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
cmake --install build --prefix /path/to/prefix
```

```cmake
find_package(crdtcxx 0.15 REQUIRED)
target_link_libraries(my_app PRIVATE crdtcxx::crdtcxx)
```

Or fetch the source with FetchContent:

```cmake
include(FetchContent)
FetchContent_Declare(crdtcxx
  GIT_REPOSITORY https://github.com/Reim-developer/crdtcxx.git
  GIT_TAG v0.15.0)
FetchContent_MakeAvailable(crdtcxx)

target_link_libraries(my_app PRIVATE crdtcxx::crdtcxx)
```

A consumer build compiles only the library: the tests, examples,
and benchmarks build by default only when crdtcxx is the top-level
project (`CRDTCXX_BUILD_TESTS`, `CRDTCXX_BUILD_EXAMPLES`, and
`CRDTCXX_BUILD_BENCHMARKS` override).

Then `#include <crdtcxx/crdtcxx.hxx>`. Requires a C++20 compiler
(gcc 13+, clang 18+, MSVC 2022+).

## Build and test

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

Tests use GoogleTest, fetched by CMake. See [docs/api.md](docs/api.md)
for the full API and the convergence rules.

## Performance

A transaction costs more than the same ops applied singly (the
price of atomicity), and the non-transactional benchmarks are
within noise of v0.5.0. See [docs/performance.md](docs/performance.md)
for the full table.

Wire compatibility: every release reads op streams and snapshots
written by all earlier 0.x releases; a stream carrying an op kind
an older reader does not know (such as a list move before v0.14.0)
is rejected whole with a clean `bad_data` error, never silently
dropped. See [docs/stability.md](docs/stability.md) for the full
compatibility contract.

## License

Dual-licensed under the MIT License and the Apache License 2.0.
See `LICENSE-MIT` and `LICENSE-APACHE`. Attribution notices are in
the `NOTICE` file.
