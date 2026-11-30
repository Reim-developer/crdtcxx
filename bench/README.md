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
decoded); "MB/s" is wire bytes. The v0.1.0 baseline was measured on
the v0.2.0 tree before any optimization (code identical to the v0.1.0
release except the version number).

## Baseline (v0.1.0 code)

Medians of 5 repetitions, g++ 13.3.0, Release, 4 CPUs:

| Benchmark | Median | Throughput |
|---|---|---|
| MapPutNew (20k new keys) | 18,947 µs | 1.06M ops/s |
| MapPutSame (20k overwrites) | 6,563 µs | 3.05M ops/s |
| ListAppend (500 inserts, 2k list) | 560,534 µs | 893 ops/s |
| ListInsertHead (500 inserts) | 496,030 µs | 1.01k ops/s |
| ListInsertMiddle (500 inserts) | 529,541 µs | 944 ops/s |
| ListRemoveHead (500 removes) | 412,729 µs | 1.21k ops/s |
| CounterInc (20k increments) | 6,346 µs | 3.15M ops/s |
| CodecDecode (100k ops) | 180,527 µs | 554k ops/s, 29.0 MiB/s |
| Save (100k ops) | 10,378 µs | 9.64M ops/s, 504 MiB/s |
| LoadFresh (100k ops) | 187,358 µs | 534k ops/s, 27.9 MiB/s |
| LoadDuplicate (100k ops, already applied) | 39,478 µs | 2.53M ops/s |
| IncrementalSave (10k new ops) | 5,275 µs | 1.90M ops/s, 101 MiB/s |
| IncrementalLoad (10k new ops) | 30,616 µs | 329k ops/s |
| Dump (2k-element list) | 602 µs | 14.1 MiB/s |

Memory (`crdtcxx_memory`, 100,002-op doc): peak RSS after build
42,476 KiB; log size 5,488,986 bytes (54.9 bytes/op); peak RSS after
save 67,264 KiB; peak RSS after load into a second doc 99,612 KiB.

Compile time (clean build, g++ 13.3.0, -j4, Release): full project
65.3 s (dominated by building googletest + google benchmark from
FetchContent), library only 5.7 s.

Profile reading (by isolation): list ops are ~1000x slower than
map/counter ops — every insert/remove rebuilds `visible_sequence()`
(O(n log n), `std::map` + sort + `std::function` DFS). LoadFresh
(534k/s) vs LoadDuplicate (2.53M/s) isolates apply+record at
~1.5 µs/op against decode at ~0.4 µs/op. MapPutNew is ~3x
MapPutSame (one RB-tree node allocation per new key). Save is
already near memcpy speed, so its win must come from removing the
op copy-out, not from the encoder.

## v0.2.0

<!-- filled in after the optimization work -->

## What the numbers mean

- `MapPutNew` / `MapPutSame`: put throughput on the root map.
  New keys grow the map and the op log; same key re-puts one entry.
- `ListAppend` / `ListInsertHead` / `ListInsertMiddle`: insert
  throughput into a 2k-element list (2k inserts per iteration).
- `ListRemoveHead`: remove throughput from the head of a 10k list.
- `CounterInc`: increment throughput on one counter.
- `CodecDecode`: decode + apply + record a 100k-op log into a fresh doc.
- `LoadDuplicate`: load a 100k-op log the doc already has — decode +
  duplicate check only, no apply.
- `Save`: serialize a 100k-op doc (copy ops out of the log + encode).
- `IncrementalSave` / `IncrementalLoad`: divergent replicas, 10k new
  ops — save the delta / apply the delta.
- `Dump`: canonical text dump of a 2k-element list.
- `crdtcxx_memory`: peak RSS for the 100k-op mixed doc, plus log size.
