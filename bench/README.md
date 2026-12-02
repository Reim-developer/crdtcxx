# Benchmarks

Run (Release build, this machine — 4 CPUs, g++ 13.3.0):

```sh
cmake -S . -B /tmp/crdt-bench -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/crdt-bench -j4 --target crdtcxx_bench
/tmp/crdt-bench/crdtcxx_bench --benchmark_repetitions=5 \
    --benchmark_report_aggregates_only=true
/tmp/crdt-bench/crdtcxx_memory   # peak RSS for a ~100k-op doc
```

Numbers below are medians of 5 repetitions, same machine, same flags.
"ops/s" counts library operations (one put / insert / increment / op
decoded); "MB/s" is wire bytes.

## A note on the numbers (read this first)

The first baseline table published with this harness was WRONG, and
the v0.2.0 work caught it. Every benchmark that builds a fresh doc
per iteration used a trailing `state.PauseTiming()` after the timed
section. In Google Benchmark 1.8.3, `StopTimer()` banks a bogus
interval from a stale start time when called while already paused
(its `BM_CHECK` does not abort in a Release build), so a trailing
pause followed by the next iteration's leading pause counts the timed
section TWICE — and also counts the per-iteration teardown
(destroying a 100k-op doc costs ~22 ms). Proven with a sanity
benchmark: 10 ms timed + 50 ms paused reported 20 ms with the
trailing pause, 10 ms without it. The harness now uses exactly one
`PauseTiming` per iteration, at the top, and destroys the previous
iteration's doc at the top of the next iteration, while paused (see
the TIMING RULE comment in `bench.cxx`). All numbers below were
re-measured with the fixed harness, v0.1.0 and v0.2.0 on the same
machine. The benchmarks that never used `PauseTiming` (`Save`,
`LoadDuplicate`, `IncrementalSave`, `Dump`) match their old values,
which is what the fix predicts.

## Baseline (v0.1.0 code, fixed harness)

Medians of 5 repetitions, g++ 13.3.0, Release, 4 CPUs:

| Benchmark | Median | Throughput |
|---|---|---|
| MapPutNew (20k new keys) | 8,350 µs | 2.40M ops/s |
| MapPutSame (20k overwrites) | 3,121 µs | 6.41M ops/s |
| ListAppend (500 inserts, 2k list) | 274,766 µs | 1.82k ops/s |
| ListInsertHead (500 inserts) | 198,920 µs | 2.51k ops/s |
| ListInsertMiddle (500 inserts) | 271,159 µs | 1.84k ops/s |
| ListRemoveHead (500 removes) | 204,790 µs | 2.44k ops/s |
| CounterInc (20k increments) | 2,999 µs | 6.67M ops/s |
| CodecDecode (100k ops) | 86,498 µs | 1.16M ops/s, 60.6 MiB/s |
| Save (100k ops) | 9,971 µs | 10.03M ops/s, 525 MiB/s |
| LoadFresh (100k ops) | 89,343 µs | 1.13M ops/s, 59.0 MiB/s |
| LoadDuplicate (100k ops, already applied) | 43,947 µs | 2.28M ops/s |
| IncrementalSave (10k new ops) | 5,199 µs | 1.92M ops/s, 102.5 MiB/s |
| IncrementalLoad (10k new ops) | 8,455 µs | 1.21M ops/s |
| Dump (2k-element list) | 544 µs | 15.6 MiB/s |

Memory (`crdtcxx_memory`, 100,002-op doc): peak RSS after build
42,476 KiB; log size 5,488,986 bytes (54.9 bytes/op); peak RSS after
save 67,264 KiB; peak RSS after load into a second doc 99,612 KiB.

Compile time (clean build, g++ 13.3.0, -j4, Release): full project
65.3 s (dominated by building googletest + google benchmark from
FetchContent), library only 5.7 s.

Profile reading (by isolation): list ops are ~1000x slower than
map/counter ops — every insert/remove rebuilds `visible_sequence()`
(O(n log n), `std::map` + sort + `std::function` DFS). LoadFresh
(1.13M/s) vs LoadDuplicate (2.28M/s) isolates apply+record
(~0.45 µs/op) against the duplicate-id check (~0.16 µs/op); pure
decode, measured directly, is ~0.30 µs/op in v0.1.0 (3.32M ops/s),
so decode is about a quarter of the load path and apply+record
about three quarters. MapPutNew is ~3x MapPutSame (one RB-tree node
allocation per new key). Save is already near memcpy speed, so its
win must come from removing the op copy-out, not from the encoder.

## v0.2.0 (same machine, same flags, fixed harness)

Median of two full runs (each a median of 5 repetitions):

| Benchmark | Median | Throughput | vs v0.1.0 |
|---|---|---|---|
| MapPutNew | 6,031 µs | 3.32M ops/s | +38% |
| MapPutSame | 3,569 µs | 5.60M ops/s | -13% |
| ListAppend | 182 µs | 2.75M ops/s | 1510x |
| ListInsertHead | 283 µs | 1.77M ops/s | 705x |
| ListInsertMiddle | 4,743 µs | 105k ops/s | 57x |
| ListRemoveHead | 1,222 µs | 409k ops/s | 168x |
| CounterInc | 3,422 µs | 5.85M ops/s | -12% |
| CodecDecode | 15,839 µs | 6.32M ops/s, 331 MiB/s | +90% * |
| Save | ~4,900 µs | ~21M ops/s, ~1.1 GiB/s | +109% |
| LoadFresh | 62,237 µs | 1.61M ops/s, 84.1 MiB/s | +43% |
| LoadDuplicate | 27,930 µs | 3.58M ops/s | +57% |
| IncrementalSave | 3,452 µs | 2.93M ops/s, 156 MiB/s | +53% |
| IncrementalLoad | 8,908 µs | 1.12M ops/s | -7% |
| Dump | 73 µs | 116.7 MiB/s | 7.5x faster |

Memory (`crdtcxx_memory`, 100,002-op doc): peak RSS after build
40,320 KiB; log size 5,488,986 bytes (54.9 bytes/op — the wire
format is unchanged); peak RSS after save 48,128 KiB; peak RSS after
load into a second doc 98,892 KiB.

Compile time (clean build, g++ 13.3.0, -j4, Release): library only
6 s, the same as v0.1.0 measured the same way on the same machine —
the templating costs nothing measurable. Full project 78 s vs 65.3 s
is the FetchContent test/bench dependencies plus machine load, not
the library (the library is 6 s of it either way).

The three small negatives are real and understood, not noise:
`MapPutSame`/`CounterInc` operate on a single key/counter, where a
hash + bucket probe costs more than a one-node RB-tree find — the
hash tables win at scale (`MapPutNew` +38%) and lose slightly on
one-element maps. `IncrementalLoad` (-7%) is essentially flat: its
delta is pure map puts, where per-key string hashing roughly cancels
the faster decode. See `docs/performance.md` for the per-change
breakdown.

\* `CodecDecode`: the v0.2.0 figure (6.32M ops/s) is true decode,
median of two runs (6.13M, 6.52M); the v0.1.0 baseline (3.32M) was
measured the same way on the v0.1.0 tree with the identical
5,488,986-byte log. The v0.1.0 table above still lists the old
1.16M figure, which measured load, not decode.

## What the numbers mean

- `MapPutNew` / `MapPutSame`: put throughput on the root map.
  New keys grow the map and the op log; same key re-puts one entry.
- `ListAppend` / `ListInsertHead` / `ListInsertMiddle`: insert
  throughput into a 2k-element list (500 inserts per iteration).
- `ListRemoveHead`: remove throughput from the head of a 2k list.
- `CounterInc`: increment throughput on one counter.
- `CodecDecode`: pure decode of a 100k-op log (bytes → ops, no apply,
  no record). Before 2026-11-30 it loaded the log into a fresh doc —
  the same workload as `LoadFresh` — so the old 1.16M/1.61M figures
  were load numbers, not decode. True decode: v0.1.0 3.32M ops/s,
  v0.2.0 6.32M ops/s (+90%).
- `LoadDuplicate`: load a 100k-op log the doc already has — decode +
  duplicate check only, no apply.
- `Save`: serialize a 100k-op doc (copy ops out of the log + encode).
- `IncrementalSave` / `IncrementalLoad`: divergent replicas, 10k new
  ops — save the delta / apply the delta.
- `Dump`: canonical text dump of a 2k-element list.
- `TextInsertRun`: 100 inserts of a 100-char run at the tail of a
  text node (10,000 chars, 100 ops). Compare with
  `ListInsertCharPerChar`: the same 10,000 chars as 10,000
  per-character list inserts.
- `TextInsertLongPaste`: one 10,000-char paste as a single op.
- `TextDelete`: 100 deletes of 100 chars from the head of a
  10,000-char text.
- `crdtcxx_memory`: peak RSS for the 100k-op mixed doc, plus log size.

## v0.5.0 (medians of 3 full runs, same machine and flags)

| Benchmark | Median | Throughput | vs v0.4.0 |
|---|---|---|---:|
| MapPutNew | 6,224 µs | 3.21M ops/s | -13% * |
| MapPutSame | 3,426 µs | 5.84M ops/s | -1% |
| ListAppend | 144 µs | 3.47M ops/s | 0% |
| ListInsertHead | 228 µs | 2.19M ops/s | +3% |
| ListInsertMiddle | 2,807 µs | 178k ops/s | +1% |
| ListRemoveHead | 839 µs | 596k ops/s | +1% |
| CounterInc | 3,418 µs | 5.85M ops/s | +1% |
| CodecDecode | 8,286 µs | 12.08M ops/s | -13% * |
| Save | 3,655 µs | 27.66M ops/s | +3% |
| LoadFresh | 50,467 µs | 1.98M ops/s | 0% |
| LoadDuplicate | 23,107 µs | 4.33M ops/s | -9% |
| IncrementalSave | 3,316 µs | 3.02M ops/s | +11% |
| IncrementalLoad | 5,469 µs | 1.83M ops/s | -4% |
| Dump | 79 µs | — | -6% |
| TextInsertRun | 1,449 µs | 69k ops/s (145 ns/char) | new |
| TextInsertLongPaste | 1,166 µs | 8.6k chars/ms (117 ns/char) | new |
| TextDelete | 5,326 µs | 19k ops/s (53 µs/op) | new |
| ListInsertCharPerChar | 3,383 µs | 2.96M ops/s (338 ns/char) | new |

\* The two `-13%` rows are full-suite medians; focused
re-measurement (4 interleaved rounds of just those benchmarks)
gives MapPutNew +6% and CodecDecode +1% — both inside the noise
band. See `docs/performance.md` for the full investigation,
including the two regressions found and fixed in this release
(the quadratic range delete and the 40 → 56 byte patch record).

## v0.6.0 (medians of 3 full runs, same machine and flags)

| Benchmark | Median | Throughput | vs v0.5.0 |
|---|---|---|---:|
| MapPutNew | 6,135 µs | 3.26M ops/s | +3% |
| MapPutSame | 3,414 µs | 5.86M ops/s | -4% |
| ListAppend | 152 µs | 3.29M ops/s | -4% |
| ListInsertHead | 253 µs | 1.98M ops/s | -5% |
| ListInsertMiddle | 2,838 µs | 176k ops/s | +2% |
| ListRemoveHead | 853 µs | 586k ops/s | +1% |
| CounterInc | 3,613 µs | 5.54M ops/s | -6% |
| CodecDecode | 8,502 µs | 11.76M ops/s | +2% |
| Save | 3,756 µs | 26.62M ops/s | -6% |
| LoadFresh | 47,943 µs | 2.09M ops/s | +7% |
| LoadDuplicate | 25,346 µs | 3.95M ops/s | -7% |
| IncrementalSave | 3,161 µs | 3.16M ops/s | +8% |
| IncrementalLoad | 4,789 µs | 2.09M ops/s | +10% |
| Dump | 82 µs | — | -5% |
| TextInsertRun | 1,503 µs | 67k ops/s (150 ns/char) | -3% |
| ListInsertCharPerChar | 3,541 µs | 2.82M ops/s (354 ns/char) | -4% |
| TextInsertLongPaste | 1,151 µs | 8.7k chars/ms (115 ns/char) | -2% |
| TextDelete | 5,439 µs | 18k ops/s (54 µs/op) | -1% |
| SingleOps100 | 26 µs | 3.85M ops/s (260 ns/op) | new |
| Transaction100 | 66 µs | 1.53M ops/s (655 ns/op) | new |

Every non-transactional benchmark is inside the ±10% noise
band. Two rows looked worse in an earlier full-suite run
(CounterInc -26%, IncrementalSave -32%) and both turned out to
be transient VM noise — focused re-measurement puts them at
-4% to -6% with overlapping distributions. See
`docs/performance.md` for the full investigation, including the
two regressions found and fixed in this release (the op growing
176 → 192 bytes, which cost MapPutSame and CounterInc ~25%
until the group id was shrunk to a Lamport, and the triple node
lookup per op, which cost ListInsertCharPerChar 11% until the
node was resolved once).

## v0.11.0: session sync and large-doc scale (medians of 3)

Measured on a 1.5-CPU VM (the tables above used 4 CPUs), so
compare within this section only. New benchmarks cover the
sync-session loop and the per-sync costs that should track
the delta, not the doc:

| Benchmark | Median | Note |
|---|---:|---|
| StateVectorLarge (100k ops) | 2,369 µs | tracks op count today |
| IncrementalSaveSmallDelta (10 ops, 100k log) | 2,178 µs | tracks log size today |
| SessionSyncLarge (100k ops to empty peer) | 155,899 µs | 642k items/s |
| SessionSyncDelta (100 ops, both at 100k) | 74,655 µs | dominated by the two rows above |
| SessionSyncSnapshotFallback (compacted 100k to empty) | 70,319 µs | snapshot path |
| LoadFresh (100k ops) | 67,544 µs | 1.48M ops/s |
| IncrementalLoad (10k new ops) | 7,121 µs | 1.41M ops/s |
| SnapshotLoad (100k ops) | 6,930 µs | |
| Compact (100k ops) | 32,947 µs | |

Memory (`crdtcxx_memory`, 100,002-op doc): peak RSS after
build 97,980 KiB; log size 6,289,002 bytes (62.9 bytes/op);
peak RSS after load into a second doc 174,396 KiB.

The two "tracks the log" rows are the known costs the next
optimization round targets: `state_vector()` and
`save_incremental()` both scan the op log, so a session
exchange on a large doc pays milliseconds per message
before any op moves. `SessionSyncDelta` is almost entirely
that scan cost; the 100 ops themselves are noise beside it.
