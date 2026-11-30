# crdtcxx

A C++20 CRDT / local-first sync engine. One document type, `crdt::doc`:
a JSON-like tree (maps, ordered lists, scalars, counters, and text
nodes whose characters merge individually) replicated by an op log.
Any two replicas that have applied the same set of ops hold the same
visible state, regardless of the order the ops arrived in. Mutations
can be staged in a `crdt::transaction` and applied as one atomic
group, locally and on every peer — a peer that has received only
part of a group observes nothing of it until every member arrives.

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

v0.6.0 adds atomic multi-op transactions (`crdt::transaction`,
see [docs/api.md](docs/api.md)): stage several mutations and
commit them as one atomic group, or discard them. A 100-op
transaction takes 65.5 µs against 26.0 µs for 100 single ops
(2.5x slower — the price of atomicity: a scratch doc plus
commit-time re-validation), with the same 100 ops and 13 bytes
of wire overhead per member op. The non-transactional
benchmarks are all within noise of v0.5.0 (MapPutSame -4%,
CounterInc -6%, CodecDecode +2%, LoadFresh +7%). Two
regressions found by the benchmark suite were fixed in this
release: the op growing 176 → 192 bytes, which cost MapPutSame
and CounterInc ~25% until the group id was shrunk to a Lamport
(op 184 bytes), and the node being looked up three times per
op, which cost ListInsertCharPerChar 11% until it was resolved
once. See [docs/performance.md](docs/performance.md) for the
full before/after table and the investigations.

Wire compatibility: the format version stays 1, and a v0.6.0 save with
no transaction is byte-identical to the save v0.5.0 would have written —
old readers load it fine. A save containing a transaction is NOT readable
by v0.5.0 or earlier: the old decoder rejects it with a clean
`bad_data` error, never silently dropping the group. A save containing
text ops is likewise NOT readable by v0.4.0 or earlier, as in v0.5.0.

v0.5.0 adds the text type (per-character collaborative text, code-point
indices over UTF-8, one op per inserted run). Typing 10,000 characters
as text takes 1.45 ms in 100 ops, against 3.38 ms in 10,000 per-character
list inserts; a 10,000-character paste is a single op (1.17 ms). Two
regressions found by the benchmark suite were fixed in this release:
a quadratic range delete (472 ms → 5.5 ms for 100 deletes of 100 chars
from a 10,000-char text) and a patch-record growth from 40 to 56 bytes
that cost MapPutNew 13% (the record is back to 40 bytes, with a
compile-time assertion). After the fixes, the existing benchmarks are
within noise of v0.4.0 (MapPutNew +6%, CodecDecode +1%, LoadDuplicate
+8% in focused re-measurement). See [docs/performance.md](docs/performance.md)
for the full before/after table and the investigations.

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
