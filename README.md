# crdtcxx

A C++20 CRDT / local-first sync engine. One document type, `crdt::doc`:
a JSON-like tree (maps, ordered lists, scalars, counters) replicated by
an op log. Any two replicas that have applied the same set of ops hold
the same visible state, regardless of the order the ops arrived in.

The library is single-threaded, does no I/O and no networking. Sync is
byte buffers in, byte buffers out — you bring the transport.

## Example

```cpp
#include "crdtcxx/crdtcxx.hxx"
#include <cstdio>
#include <vector>
int main() {
    crdt::doc alice, bob;
    alice.put({}, "title", crdt::value{"Shopping"});
    alice.make_list({}, "lines");
    alice.insert({crdt::path_segment::key_of("lines")}, 0, crdt::value{"milk"});
    std::vector<std::uint8_t> bytes;
    alice.save(bytes);
    bob.load(bytes);  // bob now holds the same note
    std::string out;
    bob.dump(out);
    std::printf("%s\n", out.c_str());  // {"lines":["milk"],"title":"Shopping"}
}
```

See `examples/demo.cxx` for two peers editing concurrently and syncing
incrementally.

## Build and test

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

Requires a C++20 compiler (gcc 13+, clang 18+, MSVC 2022+). Tests use
GoogleTest, fetched by CMake. See [docs/api.md](docs/api.md) for the
full API and the convergence rules.

## Performance

v0.4.0 adds the `take_patches()` change-observation API with no
wire format change. The first implementation of patch collection
slowed the mutation hot paths by 45–89% (a `std::vector` of
96-byte string/variant records, reallocated on every doubling);
the shipped design stores a 40-byte trivially-copyable record
(op id + apply-time list indices + clamped counter delta, path
and payload recovered from the op log at drain time) in
fixed-size blocks, and the hot paths measure 0–9% slower in
focused re-runs (map puts ~0%, counter increments ~-2%, list
appends ~-9%). Compile time is 5.65 s → 6.50 s library-only.
Memory is +8% RSS on a 100k-op doc (the node grew 224 → 288
bytes: holder links plus the counter's running sum). See
[docs/performance.md](docs/performance.md) for the full
before/after table, the regression investigation, and the two
things tried and reverted on benchmark evidence (the blob-encoded
record and a `since.find` hoist for IncrementalSave, whose -26%
does not reproduce in a dedicated timing driver).

## License

Dual-licensed under the MIT License and the Apache License 2.0.
See `LICENSE-MIT` and `LICENSE-APACHE`.
