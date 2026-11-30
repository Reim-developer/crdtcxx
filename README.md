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

v0.3.0 is a performance release: same API, same wire format. The
flat hash map and the arena allocator attack the two costs the
v0.2.0 profile named — hash probes and per-op allocation — and the
decoder's duplicate check turned out to be the biggest single win:
list operations are 22–65% faster, decode is 2.1x (6.00M →
12.52M ops/s), load is up 12–44%, and `save()` runs at ~29.6M
ops/s. Two negatives are real and reported honestly: single-key
put is -13% in the full suite (an isolated check shows ~0% — the
gap appears only right after `MapPutNew` in the suite, most likely
heap/cache-state sensitivity), and incremental save is -26%
(unexplained, most plausibly code layout in the `doc.cxx`
translation unit — its code path is untouched). The flat map and
the arena cost nothing measurable at compile time — library-only
clean build is 6.2 s, vs 6 s in v0.2.0. Memory is +10% RSS on a
100k-op doc (inline storage with 1.43x slack on a 104-byte map
entry). See [docs/performance.md](docs/performance.md) for the
full before/after table, the profile evidence per change, and the
two things tried and reverted on benchmark evidence (a vector op
log and an arena-allocated log).

## License

Dual-licensed under the MIT License and the Apache License 2.0.
See `LICENSE-MIT` and `LICENSE-APACHE`.
