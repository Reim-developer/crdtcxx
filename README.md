# crdtcxx

A C++20 CRDT / local-first sync engine. One document type, `crdt::doc`:
a JSON-like tree (maps, ordered lists, scalars, counters) replicated by
an op log. Any two replicas that have applied the same set of ops hold
the same visible state, regardless of the order the ops arrived in.

The library is single-threaded, does no I/O and no networking. Sync is
byte buffers in, byte buffers out — you bring the transport.

## Example

```cpp
#include "crdtcxx/crdtcxx.h"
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

## License

Dual-licensed under the MIT License and the Apache License 2.0.
See `LICENSE-MIT` and `LICENSE-APACHE`.
