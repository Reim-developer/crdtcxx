# crdtcxx performance

## v0.3.0

v0.3.0 is a performance release: same public API, same wire format,
same convergence rules. The v0.2.0 profile said the remaining cost
was hash probes plus per-op allocation, not decode/save — and the
numbers below bear that out. The flat hash map and the arena
allocator attack exactly those two costs; the decoder's duplicate
check turned out to be the single biggest remaining win. Numbers
are medians of 5 interleaved full runs (each run is itself the
median of 3 repetitions), g++ 13.3.0 Release, this machine,
same harness as v0.2.0. The v0.2.0 column was re-measured in the
same session, not copied from the v0.2.0 section below — the
harness and the machine are the same, so the deltas are
apples-to-apples.

### Before / after

| Benchmark | v0.2.0 | v0.3.0 | Change |
|---|---|---|---|
| MapPutNew (20k new keys) | 3.40M ops/s | 3.57M ops/s | +5% |
| MapPutSame (20k overwrites) | 5.96M ops/s | 5.17M ops/s | -13% |
| ListAppend (500, 2k list) | 2.84M ops/s | 3.73M ops/s | +31% |
| ListInsertHead (500) | 1.85M ops/s | 2.25M ops/s | +22% |
| ListInsertMiddle (500) | 107k ops/s | 176k ops/s | +65% |
| ListRemoveHead (500) | 413k ops/s | 589k ops/s | +43% |
| CounterInc (20k) | 6.16M ops/s | 6.29M ops/s | +2% |
| CodecDecode (100k ops) | 6.00M ops/s | 12.52M ops/s | +109% |
| Save (100k ops) | 26.67M ops/s | 29.57M ops/s | +11% |
| LoadFresh (100k ops) | 1.77M ops/s | 1.98M ops/s | +12% |
| LoadDuplicate (100k ops) | 3.66M ops/s | 5.06M ops/s | +38% |
| IncrementalSave (10k new) | 4.02M ops/s | 2.97M ops/s | -26% |
| IncrementalLoad (10k new) | 1.26M ops/s | 1.82M ops/s | +44% |
| Dump (2k list) | 117.8 MiB/s | 123.8 MiB/s | +5% |

Memory (100,002-op doc): peak RSS after build 40,344 → 44,588 KiB
(+10% — inline storage with 1.43x slack on a 104-byte map entry);
log size 5,488,986 bytes (unchanged — the wire format is identical);
peak RSS after save 48,152 → 53,804 KiB; after load into a second
doc 98,928 → 107,052 KiB.

Compile time (clean build, g++ 13.3.0, -j4, Release): library only
6.2 s (v0.2.0: 6 s). The flat map, the arena, and the templates
cost nothing measurable at compile time.

Wire format UNCHANGED, verified against a real v0.2.0 build: the
same 17-op mixed doc (maps, lists, counters, nesting, removals,
two actors) saves byte-identical logs (845 bytes, sha256
8ef6c4743521cf6906c399170b25768f04a5d8424d019e44ce5bf7d683e29ee5)
under both versions, and each version loads the other's bytes
(17 ops, identical dump). The fuzz corpus seed
`counter_overflow.hex` (the INT64_MIN round-trip case) replays
identically under both.

### What changed and why

#### 1. A flat open-addressing hash map for the node tables

`src/flat_map.hxx`: linear probing, power-of-two capacity, 7/10
max load factor, splitmix64 hashes (reusing the existing
`op_id_hash`; `std::hash<uint64_t>` is the identity on libstdc++).
No erase — no table that uses it erases. Slots live in raw storage
(`operator new` + placement new), not in a `std::vector<value_type>`,
so a grow constructs only the occupied slots and a teardown
destroys only those: the vector version value-initialized all
slots on every grow and cost O(capacity) per grow, which the
benchmark caught (MapPutSame -15% with vector storage, ~0% with
raw storage). `nodes_`, map entries, and counter slots use it;
list elements stay pointed-to (see §2) because a rehash moves
inline values and their pointers escape into `visible_` /
`children` / `parent`.

Iteration order is unspecified and never leaks into output:
`save()` iterates the op log (sorted by op id), `snapshot()`
builds a `std::map`, `counter_value()` sums exactly.

Result: `IncrementalLoad` +44% (large-table lookups on load),
`MapPutNew` +5%. The isolated microbenchmark has the flat map
1.5–1.85x faster than `unordered_map` on finds at 20k–100k
entries and equal at one entry — which is why the single-key
paths below are flat rather than faster.

#### 2. An arena allocator for nodes and list elements

`src/arena.hxx`: a bump allocator over 64 KiB blocks. Node
creation and list-element creation are pointer bumps instead of
mallocs; everything is released at once when the doc dies. The
arena does not run destructors — the doc does, explicitly, in the
right order: `node::~node()` destroys its list elements (their
children vectors and payloads), `impl::~impl()` destroys the
nodes, and the arena's blocks go last (the arena is declared
first, so its destructor runs last).

Result: `ListAppend` +31%, `ListInsertHead` +22%,
`ListInsertMiddle` +65%, `ListRemoveHead` +43%. List inserts were
paying one malloc per element (an `unordered_map` node) plus a
hash-table probe; now both are gone.

#### 3. The decoder's duplicate check uses a flat set

`decode_ops()` tracked seen op ids in a `std::unordered_set`:
one node malloc per decoded op, on the load path. A `flat_set`
(no per-op allocation, ids inline) replaces it; the duplicate-id
rejection behavior is unchanged.

Result: `CodecDecode` +109% (6.00M → 12.52M ops/s — decode was
paying a malloc per op), `LoadDuplicate` +38%,
`IncrementalLoad` +44% (with §1), `LoadFresh` +12%.

### What was tried and reverted

- **Vector op log (twice).** `log_` as `std::vector<op>` + a
  duplicate-check set, sorting in place at save: `Save` +32%,
  `IncrementalSave` +196%, `LoadDuplicate` +44% — but `MapPutNew`
  -43%, `MapPutSame` -38%, `LoadFresh` -27%. `sizeof(op)` is 168
  bytes; the vector's doubling growth moves every live op ~1.6x
  amortized per record, and gprof puts `record()` + the op move
  ctor at ~79% of the mutation path. The first prototype blamed
  the `unordered_set` duplicate check; the re-prototype with a
  flat set proved the set was never the problem — the moves were.
  `log_` stays a `std::map`. A chunked log (fixed-size op blocks:
  no moves, stable addresses, contiguous save iteration) is the
  untried alternative if the log is revisited.
- **Arena-allocated log nodes.** The `std::map` with a stateful
  `arena_allocator` carving RB nodes from the arena: the allocator
  wins in isolation (bare map inserts 172 ns/op vs 267 ns/op for
  malloc, and equal-or-faster interleaved with flat-table work)
  but the doc got slower everywhere that matters (`MapPutNew`
  -36%, `ListInsertMiddle` -41%, `LoadFresh` -8%), while
  `IncrementalSave` improved +54%. Five experiments (block size,
  three isolation microbenchmarks, gprof) could not identify the
  mechanism — gprof's attribution is unusable here (it puts 78%
  of samples in a `_Hashtable::_M_rehash` nothing calls, the same
  misattribution class as the v0.2.0 `random_actor_id` case). The
  change was reverted on the numbers; the log stays on
  `std::allocator`. The arena keeps nodes and elements only.

### The two negatives

- `MapPutSame` (-13%) in the full suite: the v0.3.0 runs bounce
  (4.31–5.66M) while v0.2.0 is tight (5.91–6.10M). A dedicated
  isolated check (5 repetitions, only this benchmark) shows the
  two binaries equal (~5.2–5.7M both ways, and the machine itself
  collapses a v0.2.0 run to 3.31M), so the gap appears only when
  the benchmark runs right after `MapPutNew` in the full suite —
  most likely heap/cache-state sensitivity to the preceding
  benchmark's freed 13 MB entries table, not a per-put cost (the
  isolated microbenchmark has the flat map equal-or-faster at one
  entry, and the put-driver shows the same). Reported as measured
  in the suite; the isolated number is ~0%.
- `IncrementalSave` (-26%) is real and consistent (v0.3.0 tight
  at 2.84–3.16M vs v0.2.0 at 3.36–4.21M, and a dedicated
  5-repetition interleaved check confirms -18%). Its code path is
  untouched by this release — same `std::map` iteration, same
  encoder, same `since` lookup — so the cause is most plausibly
  code generation / binary layout in the `doc.cxx` translation
  unit, the same class as `Save`'s +11% (also untouched). It is
  the one genuine regression in the release; the save path it
  shares with `Save` is up, and the incremental path itself
  encodes only 10k of 110k iterated ops, so the cost is the
  iteration, not the encoding.

### Regression test added

`Sync.RemoveForMissingElementBuffers`: a list_remove whose target
element has not arrived yet must buffer in pending, not crash.
The first version of the elements conversion dereferenced the
flat_map `find` result before the null check and segfaulted on
this exact shape (also covered by `fuzz/corpus/shuffled.hex`).
The test segfaults (exit 139) on the unfixed code and passes
with the fix.

## v0.2.0 performance

v0.2.0 is a performance release: same public API, same wire format,
same convergence rules. Every change below was driven by measurement:
benchmark first (`bench/`, Google Benchmark), profile by isolation,
then template the measured hot path. Numbers are medians of 5
repetitions, g++ 13.3.0 Release, this machine (4 CPUs), fixed
harness — see `bench/README.md` for the full table and for the
harness bug the v0.2.0 work caught (a trailing `PauseTiming` that
double-counted every timed section in the first baseline).

### Before / after (fixed harness)

| Benchmark | v0.1.0 | v0.2.0 | Change |
|---|---|---|---|
| MapPutNew (20k new keys) | 2.40M ops/s | 3.32M ops/s | +38% |
| MapPutSame (20k overwrites) | 6.41M ops/s | 5.60M ops/s | -13% |
| ListAppend (500, 2k list) | 1.82k ops/s | 2.75M ops/s | 1510x |
| ListInsertHead (500) | 2.51k ops/s | 1.77M ops/s | 705x |
| ListInsertMiddle (500) | 1.84k ops/s | 105k ops/s | 57x |
| ListRemoveHead (500) | 2.44k ops/s | 409k ops/s | 168x |
| CounterInc (20k) | 6.67M ops/s | 5.85M ops/s | -12% |
| CodecDecode (100k ops) | 3.32M ops/s | 6.32M ops/s | +90% |
| Save (100k ops) | 10.03M ops/s | ~21M ops/s | +109% |
| LoadFresh (100k ops) | 1.13M ops/s | 1.61M ops/s | +43% |
| LoadDuplicate (100k ops) | 2.28M ops/s | 3.58M ops/s | +57% |
| IncrementalSave (10k new) | 1.92M ops/s | 2.93M ops/s | +53% |
| IncrementalLoad (10k new) | 1.21M ops/s | 1.12M ops/s | -7% |
| Dump (2k list) | 544 µs | 73 µs | 7.5x faster |

CodecDecode correction (2026-11-30): the v0.1.0/v0.2.0 figures
above for `CodecDecode` are true decode — bytes → ops, no apply,
no record. The earlier 1.16M → 1.61M (+39%) measured the same
workload as `LoadFresh` (load a log into a fresh doc), not decode:
the old `BM_CodecDecode` was a duplicate of `LoadFresh`. The
benchmark now calls `decode_ops` directly; the v0.1.0 baseline
(3.32M ops/s) was measured the same way on the v0.1.0 tree, same
5,488,986-byte log. True decode is 6.32M ops/s in v0.2.0, +90% —
and it means decode is only ~25% of the load path; apply+record
is the remaining ~70% (see §2).

Memory (100,002-op doc): peak RSS after build 42,476 → 40,320 KiB;
log size 5,488,986 bytes (unchanged — the wire format is identical);
peak RSS after save 67,264 → 48,128 KiB; after load into a second
doc 99,612 → 98,892 KiB.

Compile time (clean build, g++ 13.3.0, -j4, Release): library only
6 s, the same as v0.1.0 measured the same way on the same machine.
The templating costs nothing measurable; the full-project time
(78 s vs 65.3 s) is the FetchContent test/bench dependencies plus
machine load, not the library.

### What changed and why (profile evidence per change)

#### 1. The RGA visible sequence is maintained incrementally

Profile: list ops were ~1000x slower than map/counter ops. Every
insert/remove rebuilt `visible_sequence()` from scratch — O(n log n),
a `std::map` plus a sort plus a `std::function` DFS — so a 2k-element
list cost ~1 ms per insert.

Now each list node keeps its visible sequence cached, plus
per-element children lists (sorted by id descending) and parent
pointers. An insert/remove computes its index with one ancestor walk
(chasing pointers, no map lookups) and splices the element in; the
index is the count of visible elements that precede it (higher-id
siblings' subtrees plus one per visible ancestor). Appends take an
O(1) fast path: when the parent is the last visible element, the new
element goes at the end, no walk at all. Subtree counts are LAZY —
memoized per list version, computed iteratively — because a walk only
ever reads a count at a branch point, and a chain's counts are never
read. That laziness matters: the first version of this change bumped
counts eagerly and made `LoadFresh` 26x SLOWER (534k → 21.8k ops/s),
because loading a 20k-deep append chain walked the whole chain on
every op. The benchmark caught it; lazy counts fixed it
(LoadFresh 1.61M ops/s, +43%).

Result: append 1510x, head insert 705x, middle insert 57x, head
remove 168x, dump 7.5x. Append chains stay O(1) per op; the
remaining cost on a 20k-deep chain is the O(depth) pointer walk for
middle inserts, which reads (never writes) cold lines.

#### 2. Hash tables for the node lookups

Profile: `MapPutNew` was ~3x `MapPutSame` — one RB-tree node
allocation per new key — and `LoadFresh` vs `LoadDuplicate` isolated
apply+record (~0.45 µs/op) against the duplicate-id check
(~0.16 µs/op). Pure decode, measured directly (bytes → ops, no
apply, no record), is ~0.16 µs/op (6.3M ops/s): decode is about a
quarter of the load path, apply+record about three quarters — so the
lookup structures were a real share of the sync path.

`nodes_`, map entries, list elements, counter slots, the decoder's
duplicate-id set, and `load()`'s pending-duplicate check all moved
from `std::map`/`std::set` to unordered containers. `std::hash<uint64_t>`
is the identity on libstdc++, which would cluster sequential Lamport
timestamps, so op ids hash through a splitmix64 finalizer. `log_`
deliberately stays a `std::map`: `save()` relies on its sorted
iteration for byte-identical logs (the convergence property test
checks byte identity).

Result: `MapPutNew` +38%, `LoadDuplicate` +57%, `LoadFresh` +43%
(together with the codec work below).

#### 3. Templated codec: compile-time dispatch + streaming encoder

Profile: pure decode ran ~0.16 µs/op (6.3M ops/s), and `Save` was
already near memcpy speed (525 MiB/s), so its win had to come from
removing the op copy-out, not from the encoder.

The runtime switches on op kind and payload tag are now template
specializations selected through `constexpr` tables of function
pointers — one per op kind, one per payload tag, for encode and
decode — so the kind/tag is a compile-time constant inside each
handler: no switch, no variant visitation (`std::get` reads a known
index). The writer/reader use `memcpy` fast paths on little-endian
hosts (`if constexpr` on `std::endian`, byte loops elsewhere).
`save()` and `save_incremental()` gain a streaming encoder that
writes straight from the log, op by op, with no intermediate
op-vector copy (the count is a placeholder patched in `finish()`).

Result: `Save` 10.03M → ~21M ops/s (2.1x, ~1.1 GiB/s),
`IncrementalSave` +53%, `CodecDecode` +90% (true decode; the
earlier +39% figure measured load, not decode — see below).

Wire format UNCHANGED, verified against a real v0.1.0 build: the
same 20-op mixed doc saves byte-identical logs (1003 bytes) under
both versions, and each version loads the other's bytes (20 ops,
0 pending, identical dump).

#### 4. `record()` moves ops instead of copying them

Every op is applied first, then recorded, then never read again, so
`record()` takes an rvalue op and moves it into the log: the key
string and payload string (when heap-allocated) transfer into the
log node instead of being copied. The win is small on the benchmark
keys (short/SSO) and real for heap-allocated keys and payload
strings.

#### What was tried and reverted

- A per-actor clock cache in `record()` (to make `state_vector()`
  O(actors) instead of O(log size)) cost ~130 ns per recorded op — a
  cold heap line on the mutation path — and cut `MapPutSame`
  2.48M → 1.85M ops/s and `CounterInc` 2.70M → 1.93M ops/s,
  back-to-back against the previous commit on the same machine, while
  `state_vector()` is called once per sync round. The cache cost far
  more than it saved. `state_vector()` stays an O(log size) scan; the
  lesson is recorded in a comment on `record()`.

### The three small negatives

- `MapPutSame` (-13%) and `CounterInc` (-12%) operate on a single
  key/counter, where a hash + bucket probe costs more than a
  one-node RB-tree find. The hash tables win at scale (`MapPutNew`
  +38%) and lose slightly on one-element maps. That is the honest
  trade-off of the change, not noise: it reproduces back-to-back on
  the same machine.
- `IncrementalLoad` (-7%) is essentially flat: its delta is pure map
  puts, where per-key string hashing roughly cancels the faster
  decode. Under the first (broken) harness it looked like -17%; the
  fixed harness shows the real -7%.
