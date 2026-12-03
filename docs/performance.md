# crdtcxx performance

## v0.15.0

v0.15.0 adds a fluent API (editor chains, chaining
transactions, checked chains), an allocator policy
(`basic_doc<Alloc>`), path precomputation, and build
toggles. Core semantics, the wire format, and the snapshot
format are unchanged. Numbers are CPU-time medians of
interleaved A/B runs, g++ 13.3.0 Release, this machine;
read small deltas against the ±10% noise floor.

### Path precomputation

`path_segment` now carries its key's resolution hash
(computed at construction with a small FNV-1a variant),
map entry tables probe with that same hash, `path` keeps
up to four segments inline, and `resolve_target` walks
the parent prefix in place instead of copying it.

| Benchmark | v0.14.0 | v0.15.0 | Change |
|---|---|---|---:|
| PathGetDeep (prebuilt path, depth 7) | 164 ns | 75 ns | -54% |
| PathGetDeepLiteral (path rebuilt per call) | 193 ns | 260 ns | +35% |
| PathPutDeep (literal parent, depth 6) | 572 ns | 645 ns | +13% |
| PathConstructLiteral (7 segments) | 115 ns | 167 ns | +45% |
| PathConstructShort (2 segments) | 43 ns | 52 ns | +21% |

The trade is explicit: resolving a path that already
exists is ~2.3x faster (no re-hash per segment, no parent
copy), while building a literal path pays ~7 ns per
segment to precompute its hash. Call sites that rebuild
deep literal paths per call pay the precompute without
reusing it; call sites that hold paths (the usual shape
for repeated access) win. Headline benches move a few
percent against v0.14.0 (MapPutNew +3%, MapPutSame +3%,
Save +2%, LoadFresh +6%, SessionSyncLarge unchanged) —
the cost of hashing each literal segment on the way in.

Two dead ends are worth recording: precomputing with
`std::hash<std::string>` made literal construction ~3x
slower (its murmur costs more than the lookup it
replaces), and a variable-size `memcpy` in the hash
became a PLT call per segment. The shipped hash is a
byte-loop FNV-1a with a murmur-style finalizer, small
enough to inline into the segment constructors — an
out-of-line segment constructor also loses the
literal-length optimization on the string construction
inside it, which cost more than the hash itself.

### Allocator policy

`basic_doc<Alloc>` routes the arena and op-log block
allocations through `Alloc`. Against a monotonic pool
allocator (256 KiB blocks, bump allocation, no-op free),
interleaved A/B medians are at parity with the default
allocator: MapPutNew 17.7 ms (default) vs 18.0 ms (pool),
LoadFresh and SessionSyncLarge within noise. The bulk
allocators were already block-based, so there is little
malloc traffic for a pool to remove; the policy exists
for arena and embedded users who need allocation control,
not as a speed claim. (An early bench run suggested a
38% pool win on MapPutNew; interleaved measurement
showed it was a cold-start artifact of bench ordering —
the default bench runs first in its process.)

### Fluent API

An editor chain is a facade over the same doc calls, and
measures as one: a 100-op editor chain runs 67-70 us
against 73-75 us for the same sequence written as
sequential doc calls — parity within noise, no fluent
tax.

### Build toggles

`CRDTCXX_NO_TEXT` and `CRDTCXX_NO_COUNTER` exclude their
subsystems (API absent; their ops and snapshot nodes are
rejected). Release sizes: `libcrdtcxx.a` 931,112 ->
909,032 (NO_TEXT), 917,302 (NO_COUNTER), 895,046 (both);
a linked consumer binary 432,448 -> 411,968 with both.
The shared apply/undo/snapshot machinery stays compiled
but unreachable in toggled builds, which bounds the
saving.

## v0.14.0

v0.14.0 adds the list move operation, the presence module,
and hardening (a sanitizer CI job, a stability contract,
and three fuzz-found correctness fixes). The move operation
adds a position claim (stamp + anchor) to every list
element; sibling order now compares claim stamps instead of
element ids, which costs one extra comparison on the insert
path. Numbers are CPU-time medians of 3 interleaved runs
per version (each run the median of 3 repetitions), g++
13.3.0 Release, this machine, measured while fuzz campaigns
shared the VM — read small deltas against the ±10% noise
floor.

### Before / after

| Benchmark | v0.13.1 | v0.14.0 | Change |
|---|---|---|---:|
| Save (100k ops) | 18.3 ms | 18.0 ms | -2% |
| LoadFresh (100k ops) | 59.5 ms | 60.6 ms | +2% |
| SessionSyncLarge (100k ops) | 170 ms | 171 ms | +1% |
| MoveMiddle (200 moves, 10k list) | — | 440 ms | new |
| MoveSyncConcurrent (200 moves + 100 merges) | — | 144 ms | new |

The existing paths stay within noise of v0.13.1. Two
regressions were caught and fixed during the round: the
version-2 op normalization built a hash map over the whole
log on every ingest (SessionSyncLarge +123%), and a
session re-announce nudge cost a full update resend per
sync round (+79%). Both are now off the hot path —
normalization runs only when a batch actually carries
version-2 ops, and the nudge fires only on the
equal-but-pending case it was designed for.

### What a move costs

MoveMiddle moves a mid-list element across half of a
10,000-element list 200 times: 2.2 ms per move. The bench
list is append-built, so it is a chain — each element's
parent is its predecessor — and the element at index 2500
carries a ~7,500-element descendant segment. A move
relocates the whole segment in the visible sequence and
emits one patch per relocated visible element, so the cost
scales with the segment, not the list: moving a leaf
element (no descendants) is a treap split/merge plus a
sibling relink, independent of list size. A move that forms
a position cycle rebuilds that list's order
deterministically instead — O(n log n) in the list's
element count — which is the rare path; ordinary acyclic
moves stay incremental. MoveSyncConcurrent (two docs
moving in the same region and merging 100 times) runs at
~1,400 moves/s including the merges.

## v0.13.0

v0.13.0 is a performance round; no wire format or API
changed. The applied-op log was a `std::map` keyed by op id —
a tree node allocation per recorded op, pointer-chasing
lookups, tree walks on save. It is now one ascending chain
per actor in chunked raw storage (`src/op_log.hxx`):
recording move-constructs into the next slot, lookup is a
binary search with a last-position hint, and save merges the
chains in op-id order. Around it: op hashes fold into FNV-1a
as the record is written instead of encoding into a scratch
buffer first; `record()` no longer recomputes hashes the
decoder just verified; the ingest pre-scan marks ops the doc
already holds so the main loop skips those lookups; decoding
writes each op straight into its output slot. Numbers are
best medians of 3 interleaved full runs per version (each run
is itself the median of 3 repetitions), g++ 13.3.0 Release,
this machine. The v0.12.0 column was measured in the same
session. The noise floor is unchanged: ±10% between runs on
this VM's shared CPU, so deltas inside ±10% are noise unless
a focused re-measurement says otherwise.

### Before / after

| Benchmark | v0.12.0 | v0.13.0 | Change |
|---|---|---|---:|
| MapPutNew (20k new keys) | 1.47M ops/s | 1.34M ops/s | -9% * |
| MapPutSame (20k overwrites) | 1.78M ops/s | 1.80M ops/s | +1% |
| ListAppend (500, 2k list) | 1.08M ops/s | 1.23M ops/s | +14% |
| ListInsertHead (500) | 1.18M ops/s | 1.43M ops/s | +21% |
| ListInsertMiddle (500) | 134k ops/s | 140k ops/s | +4% |
| ListRemoveHead (500) | 1.33M ops/s | 1.66M ops/s | +25% |
| CounterInc (20k) | 1.96M ops/s | 1.93M ops/s | -2% |
| CodecDecode (100k ops) | 5.37M ops/s | 5.36M ops/s | 0% |
| Save (100k ops) | 6.47M ops/s | 6.70M ops/s | +4% |
| LoadFresh (100k ops) | 1.12M ops/s | 1.82M ops/s | +63% |
| LoadDuplicate (100k ops) | 2.20M ops/s | 4.69M ops/s | +113% |
| IncrementalSave (10k new) | 3.62M ops/s | 3.62M ops/s | 0% |
| IncrementalLoad (10k new) | 1.05M ops/s | 1.83M ops/s | +74% |
| SessionSyncLarge (100k ops) | 196 ms | 144 ms | -26% |
| SessionSyncDelta (small delta) | 218 µs | 170 µs | -22% |
| Dump (2k list) | 90.3 µs | 93.2 µs | -3% |
| TextInsertRun (100x 100-char) | 38.9 µs/op | 39.2 µs/op | -1% |
| ListInsertCharPerChar (10k x 1-char) | 1.03 µs/op | 0.88 µs/op | +16% |
| TextInsertLongPaste (1x 10k-char) | 3.52 ms/op | 3.44 ms/op | +2% |
| TextDelete (100x 100-char) | 101 µs/op | 96.2 µs/op | +5% |
| SingleOps100 (100 puts) | 634 ns/op | 472 ns/op | +26% |
| Transaction100 (100 puts, one tx) | 1.69 µs/op | 1.22 µs/op | +28% |
| Snapshot (churn doc) | 6.30 ms | 6.36 ms | -1% |
| Compact (churn doc) | 32.6 ms | 15.5 ms | -53% |
| SnapshotLoad (churn doc) | 9.56 ms | 9.54 ms | 0% |

\* MapPutNew is the one row that moved the wrong way on the
full-suite measurement. A focused run (200k distinct-key puts
into one doc, best of 7, interleaved) gives 213 ms on v0.12.0
against 158 ms on v0.13.0: the tree log slows as it grows
(deeper tree, colder nodes) while the chain log's per-put
cost stays flat, so the 20k-put bench sits on the side of
the crossover where the tree still wins.

### Where the time went

Loading is the headline: a fresh 100k-op load drops from
89 ms to 55 ms, and re-loading ops the doc already holds
halves (45 ms to 21 ms), because the pre-scan's marks let
the main loop skip the per-op dedup lookups it used to
repeat, and recording no longer re-hashes verified wire
ops. Compaction halves (33 ms to 15 ms): pruning filters
chains in place instead of erasing tree nodes one by one.
Session sync follows the load path down. Memory improves
slightly: peak RSS for the 100k-op bench doc goes from
99,952 KiB to 94,256 KiB after build, and from 181,744 KiB
to 170,800 KiB after loading into a second doc — the log
holds no per-op allocation overhead. What did not move:
CodecDecode (the FNV-1a record verification is inherent to
the wire format), SnapshotLoad, and Dump, none of which
touch the log's hot paths.

## v0.7.0

v0.7.0 adds snapshots and compaction (`docs/api.md`): a snapshot
materializes the applied state into a compact byte form, and
`compact()` prunes the op log and tombstoned nodes below a
stable frontier, so a long-lived doc's log stops growing. The
performance story of this version is the snapshot's size against
the log's, and a regression the benchmark suite found in the
first implementation and fixed. Numbers are medians of 3
interleaved full runs (each run is itself the median of 3
repetitions), g++ 13.3.0 Release, this machine, same harness as
v0.6.0. The v0.6.0 column was re-measured in the same session,
not copied from the v0.6.0 section below. The noise floor is the
same as v0.6.0's: this VM's shared CPU moves single benchmarks
by ±10% between runs, so any delta inside ±10% is noise unless a
focused re-measurement says otherwise.

### Before / after

| Benchmark | v0.6.0 | v0.7.0 | Change |
|---|---|---|---:|
| MapPutNew (20k new keys) | 3.35M ops/s | 3.08M ops/s | -8% |
| MapPutSame (20k overwrites) | 5.72M ops/s | 5.61M ops/s | -2% |
| ListAppend (500, 2k list) | 3.38M ops/s | 3.29M ops/s | -3% |
| ListInsertHead (500) | 2.02M ops/s | 2.14M ops/s | +6% |
| ListInsertMiddle (500) | 179k ops/s | 172k ops/s | -3% |
| ListRemoveHead (500) | 590k ops/s | 580k ops/s | -1% |
| CounterInc (20k) | 5.56M ops/s | 5.76M ops/s | +4% |
| CodecDecode (100k ops) | 10.45M ops/s | 11.24M ops/s | +7% |
| Save (100k ops) | 27.88M ops/s | 28.84M ops/s | +3% |
| LoadFresh (100k ops) | 2.11M ops/s | 2.20M ops/s | +4% |
| LoadDuplicate (100k ops) | 4.23M ops/s | 4.17M ops/s | -2% |
| IncrementalSave (10k new) | 2.93M ops/s | 3.27M ops/s | +12% |
| IncrementalLoad (10k new) | 2.09M ops/s | 2.08M ops/s | 0% |
| Dump (2k list) | 81.2 µs | 91.0 µs | -12% * |
| TextInsertRun (100x 100-char) | 15.3 µs/op | 15.5 µs/op | -2% |
| ListInsertCharPerChar (10k x 1-char) | 350 ns/op | 357 ns/op | -2% |
| TextInsertLongPaste (1x 10k-char) | 1.17 ms/op | 1.20 ms/op | -3% |
| TextDelete (100x 100-char) | 55.4 µs/op | 54.7 µs/op | +1% |
| SingleOps100 (100 puts) | 246 ns/op | 269 ns/op | -8% |
| Transaction100 (100 puts, one tx) | 629 ns/op | 649 ns/op | -3% |
| Snapshot (churn doc) | — | 7.0 ms | new |
| Compact (churn doc) | — | 49 ms | new |
| SaveCompacted (churn doc) | — | 0.9 µs | new |
| LoadCompacted (churn doc) | — | 0.5 µs | new |
| SnapshotLoad (churn doc) | — | 6.1 ms | new |

\* Dump is a 90 µs micro-benchmark on two nodes; -12% is the
full-suite median, not a focused measurement. Focused
re-measurement (back-to-back blocks of just Dump, 3 rounds)
gives v0.6.0 medians of 127–155 µs and v0.7.0 of 137–147 µs —
the distributions overlap, no reliable difference. Every other
non-snapshot row is inside ±10%.

### The headline: the snapshot is 6x smaller than the log, and compaction empties it

The churn doc is the shape snapshots exist for: 99,002 ops
whose visible state is small — 50,000 puts overwriting the same
100 keys, 20,000 list appends followed by 19,000 head removes
(1,000 elements survive), 10,000 counter increments collapsing
into one slot. Its full save is 5,176,096 bytes; its snapshot is
864,011 bytes, 6.0x smaller. The snapshot is not the visible
state (the dump is 7,524 bytes): it carries the tombstoned list
elements and the losing map puts' nodes, which convergence still
needs — a snapshot is the applied state, not a compression of
the dump. `compact()` at the full frontier takes 49 ms and
empties the log (op_count 99,002 → 0); the save after compaction
is 10 bytes and loads in 0.5 µs. Loading the snapshot into a
fresh doc takes 6.1 ms, against ~1.3 s to load the full churn
log on either version — roughly 180x faster — and the doc it
produces has an empty log, so its next save is 10 bytes too.
Compaction itself does not shrink the live doc's observed
memory: the arena never shrinks, and the transient allocations
during compact peak the allocator, so RSS after compact is
about the same or higher (~48 MB against ~35 MB for loading
the full log on the churn doc) unless the app trims. The
memory win is loading a snapshot into a fresh doc (~8 MB
against ~35 MB).

### Regression: the snapshot codec cost save() 2x at -O3

The first implementation put the snapshot codec in the same
translation unit as the op-log codec (`src/codec.cxx`). `Save`
slowed from 3.3 ms to 6.9 ms on the 100k-op log — a 2x regression
on a path the release does not touch — while a standalone driver
at -O2 measured both versions identically (7.5 ms). A bisection
build with the snapshot functions stubbed out recovered the
3.3 ms, and a hybrid build (v0.6.0 `doc.cxx` + v0.7.0
`codec.cxx`) stayed slow, so the regression is in the codec
unit, not the doc. The mechanism is inlining: in v0.6.0 the
per-kind op encoders compile to ~1.9 KB each (the payload
dispatch and the byte writer fully inlined); with the snapshot
encoder in the same unit they compile to ~0.5 KB each (outline
calls through the dispatch tables). The snapshot encoder calls
the shared payload encoder, which changes the inliner's call-site
accounting for the hot path. The fix splits the snapshot codec
into its own unit (`src/snapshot_codec.cxx`), sharing only the
byte writer/reader and the payload tag constants through
`src/codec_util.hxx`, and encodes snapshot scalars with local
helpers so the op codec's payload encoder keeps its call sites.
`Save` is back to 3.3 ms (+3% vs v0.6.0 in the table above) and
every other non-snapshot benchmark is inside the noise band.

Memory and compile time: `sizeof(value)` is still 56,
`sizeof(op)` is still 184, and the node is still 288 bytes. The
op-log wire format version stays 1; saves are byte-identical to
v0.6.0 (the 17-op crosscheck still hashes
`8ef6c4743521cf6906c399170b25768f04a5d8424d019e44ce5bf7d683e29ee5`,
845 bytes) and load on the v0.6.0 binary, while a v0.6.0 binary
rejects snapshot bytes with a clean `bad_data` — see
`docs/api.md`.

## v0.6.0

v0.6.0 adds one feature — atomic multi-op transactions
(`docs/api.md`): several mutations staged and applied as one
atomic group, locally and on every peer. The performance story
of this version is the price of atomicity and two regressions
found by the benchmark suite, measured to their mechanism, and
fixed. Numbers are medians of 3 interleaved full runs (each run
is itself the median of 3 repetitions), g++ 13.3.0 Release, this
machine, same harness as v0.5.0. The v0.5.0 column was
re-measured in the same session, not copied from the v0.5.0
section below. The noise floor is the same as v0.5.0's: this VM's
shared CPU moves single benchmarks by ±10% between runs, so any
delta inside ±10% is noise unless a focused re-measurement says
otherwise; the focused numbers are given after the table.

### Before / after

| Benchmark | v0.5.0 | v0.6.0 | Change |
|---|---|---|---:|
| MapPutNew (20k new keys) | 3.15M ops/s | 3.26M ops/s | +3% |
| MapPutSame (20k overwrites) | 6.09M ops/s | 5.86M ops/s | -4% |
| ListAppend (500, 2k list) | 3.43M ops/s | 3.29M ops/s | -4% |
| ListInsertHead (500) | 2.08M ops/s | 1.98M ops/s | -5% |
| ListInsertMiddle (500) | 174k ops/s | 176k ops/s | +2% |
| ListRemoveHead (500) | 583k ops/s | 586k ops/s | +1% |
| CounterInc (20k) | 5.86M ops/s | 5.54M ops/s | -6% |
| CodecDecode (100k ops) | 11.57M ops/s | 11.76M ops/s | +2% |
| Save (100k ops) | 28.23M ops/s | 26.62M ops/s | -6% |
| LoadFresh (100k ops) | 1.94M ops/s | 2.09M ops/s | +7% |
| LoadDuplicate (100k ops) | 4.22M ops/s | 3.95M ops/s | -7% |
| IncrementalSave (10k new) | 2.90M ops/s | 3.16M ops/s | +8% |
| IncrementalLoad (10k new) | 1.88M ops/s | 2.09M ops/s | +10% |
| Dump (2k list) | 77.6 µs | 81.5 µs | -5% |
| TextInsertRun (100x 100-char) | 14.6 µs/op | 15.0 µs/op | -3% |
| ListInsertCharPerChar (10k x 1-char) | 340 ns/op | 354 ns/op | -4% |
| TextInsertLongPaste (1x 10k-char) | 1.13 ms/op | 1.15 ms/op | -2% |
| TextDelete (100x 100-char) | 54.0 µs/op | 54.4 µs/op | -1% |
| SingleOps100 (100 puts) | — | 260 ns/op | new |
| Transaction100 (100 puts, one tx) | — | 655 ns/op | new |

Every non-transactional benchmark is inside the ±10% noise
band. Two rows looked worse in an earlier full-suite run
(CounterInc -26%, IncrementalSave -32%) and both turned out to
be transient VM noise: focused re-measurement (back-to-back
blocks, reverse order, 10 interleaved rounds) puts CounterInc
at -4% to -6% and IncrementalSave's distributions overlapping
with no reliable difference — the same class of full-suite
misleading median the v0.5.0 section documents.

### The headline: one 100-op transaction vs 100 single ops

The same 100 puts: as 100 single ops, 26.0 µs (260 ns/op,
3.85M ops/s); as one transaction (stage 100, commit once),
65.5 µs (655 ns/op, 1.53M ops/s). The transaction is 2.5x
slower in time for the same 100 ops — the price of atomicity:
staging builds a scratch copy of the doc (save + load), commit
re-validates every staged op against the doc state at commit
time, and the group is applied to the scratch and then to the
real doc, so the work is roughly doubled plus the scratch
build. The op count is identical (100 and 100) and the dumps
are byte-identical; the wire cost is 13 bytes per member op
(1,300 bytes for the 100-op group: 5,200 bytes for 100 single
puts, 6,500 for the transaction). A transaction is not a
faster way to write 100 ops — it is the only way to write 100
ops atomically.

### Regression 1: the op grew 176 -> 192 bytes, MapPutSame and CounterInc lost ~25%

The first implementation stored the group id as a full `op_id`
(16 bytes), growing `sizeof(op)` from 176 to 192 bytes.
MapPutSame slowed 27% (3,331 -> 4,371 µs) and CounterInc 22%
(3,406 -> 4,390 µs) in 5 interleaved rounds — and removing the
`validate_op` call from `apply_op` did not recover it, so the
extra validation was not the cause. A bisection build with a
dummy 16 bytes added to the v0.5.0 op reproduced the slowdown
exactly (MapPutSame 4,092 µs, CounterInc 4,262 µs), proving
the size is the mechanism: the op log is a `std::map`, so each
recorded op sits in a separately-allocated tree node, and the
16-byte growth pushes the node from the 240-byte malloc chunk
into the 256-byte one. The fix stores only the group Lamport
(`u64`, 8 bytes): a group is created by one actor's
transaction, so every member shares the actor and the group id
is `(group_lamport, the op's own actor)` — the same identity
the wire already carries (the wire sends only the Lamport).
The op is 184 bytes, the node stays in the 240-byte chunk, and
a dummy-8-bytes build measures identically to the 176-byte op
(MapPutSame 3,621 vs 3,611 µs, CounterInc 3,547 vs 3,611 µs).
The regression test is the benchmark suite itself
(MapPutSame/CounterInc in the table above); `sizeof(op)` is
184 bytes, `sizeof(value)` is still 56, and the node is still
288 bytes.

### Regression 2: validate_op looked the node up three times per op, ListInsertCharPerChar lost 11%

Extracting the checks into `validate_op` (so a group and a
single op can never disagree about validity) left every op
paying for its node three times: `validate_op` resolved it
once for the kind check, `element_exists` resolved it again
for the `after`/target check, and `apply_op` resolved it a
third time for the mutation. ListInsertCharPerChar slowed 11%
(3,411 -> 3,932 µs, distributions clearly separated), while
the 184-byte dummy build measured identically to v0.5.0
(3,448 vs 3,546 µs) — so this one was the lookups, not the
size. The fix resolves the acted node once (`resolve_node`)
and hands it to the caller: the kind check, the element
checks, and `apply_op`'s mutation all share the one lookup.
ListInsertCharPerChar is back to 3,552 µs (-3% vs v0.5.0, in
noise), MapPutSame to +2% and CounterInc to -3% in the same
focused re-measurement.

Memory and compile time: the op grew by 8 bytes (the group
Lamport), `sizeof(value)` is still 56, and the node is still
288 bytes. The wire format version stays 1; saves without a
transaction are byte-identical to v0.5.0 (the 17-op crosscheck
still hashes `8ef6c4743521cf6906c399170b25768f04a5d8424d019e44ce5bf7d683e29ee5`,
845 bytes) and load on the v0.5.0 binary, while a save
containing a transaction is rejected by v0.5.0 with a clean
`bad_data` error and an empty doc — see `docs/api.md`.

## v0.5.0

v0.5.0 adds one feature — the text type (`docs/api.md`): a text
node whose characters merge individually, reusing the RGA list
machinery, with code-point indices over UTF-8. The performance
story of this version is two regressions found by the benchmark
suite and the property tests, measured to their mechanism, and
fixed — not a speedup. Numbers are medians of 3 interleaved full
runs (each run is itself the median of 3 repetitions), g++ 13.3.0
Release, this machine, same harness as v0.4.0. The v0.4.0 column
was re-measured in the same session, not copied from the v0.4.0
section below. The noise floor is the same as v0.4.0's: this VM's
shared CPU moves single benchmarks by ±10% between runs, so any
delta inside ±10% is noise unless a focused re-measurement says
otherwise; the focused numbers are given after the table.

### Before / after

| Benchmark | v0.4.0 | v0.5.0 | Change |
|---|---|---|---:|
| MapPutNew (20k new keys) | 3.71M ops/s | 3.21M ops/s | -13% * |
| MapPutSame (20k overwrites) | 5.92M ops/s | 5.84M ops/s | -1% |
| ListAppend (500, 2k list) | 3.48M ops/s | 3.47M ops/s | 0% |
| ListInsertHead (500) | 2.12M ops/s | 2.19M ops/s | +3% |
| ListInsertMiddle (500) | 177k ops/s | 178k ops/s | +1% |
| ListRemoveHead (500) | 590k ops/s | 596k ops/s | +1% |
| CounterInc (20k) | 5.77M ops/s | 5.85M ops/s | +1% |
| CodecDecode (100k ops) | 13.83M ops/s | 12.08M ops/s | -13% * |
| Save (100k ops) | 26.81M ops/s | 27.62M ops/s | +3% |
| LoadFresh (100k ops) | 1.98M ops/s | 1.98M ops/s | 0% |
| LoadDuplicate (100k ops) | 4.78M ops/s | 4.33M ops/s | -9% |
| IncrementalSave (10k new) | 2.73M ops/s | 3.02M ops/s | +11% |
| IncrementalLoad (10k new) | 1.90M ops/s | 1.83M ops/s | -4% |
| Dump (2k list) | 74.1 µs | 78.8 µs | -6% |
| TextInsertRun (100x 100-char) | — | 14.5 µs/op | new |
| TextInsertLongPaste (1x 10k-char) | — | 1.17 ms/op | new |
| TextDelete (100x 100-char) | — | 53.3 µs/op | new |
| ListInsertCharPerChar (10k x 1-char) | — | 338 ns/op | new |

\* The two `-13%` rows are full-suite medians, not focused
measurements, and both shrink to noise when measured properly:
MapPutNew 276 → 293 ns/put (+6%) and CodecDecode 84.4 → 85.5
ns/op (+1%) in 4 interleaved rounds of just those benchmarks.
The full-suite runs share one long process with the 100k-op
log benchmarks, so heap state differs from the focused runs;
the focused numbers are the verdict. LoadDuplicate is +8% in
the same focused re-measurement (224 → 242 ns/op) — inside the
noise band, at its edge.

### The headline: text vs per-character list inserts

Building the same 10,000 characters: as text, 100 `insert_text`
ops of a 100-char run take 1.45 ms; as per-character list inserts,
10,000 ops take 3.38 ms. Text is 2.3x faster in time and 100x
fewer ops — and a 10,000-character paste is a single op
(1.17 ms, 117 ns/char). The op count is the real win: every op is
a log entry, a sync unit, and a patch record, so the text type
does not just type faster, it syncs and observes 100x less.

### Regression 1: range delete was O(N^2) (found by the new bench)

The first implementation of `delete_text` re-derived each
target's visible index by walking its ancestor chain
(`visible_index`, O(depth) — and a text is a chain, so depth ==
position). Deleting 100 characters 100 times from a 10,000-char
text took 472 ms, the last delete alone 10.5 ms: the time grew
with the tombstone count, not the live size. The fix groups the
targets in one scan of the visible sequence (target ids sorted
once for binary search) and erases each run in one `erase` call
instead of one per character: the same workload now takes 5.5 ms
(86x faster), and a single 100-char delete from a 100k-char text
takes 1.1 ms. The regression test is `Text.RangeDeleteIsNotQuadratic`
(100 deletes of 100 chars from a 10,000-char text in under
100 ms; the broken code took 472 ms) plus `Text.DuplicateDeleteTargetIsHarmless`,
which covers a second defect the rewrite closed: a forged
`text_delete` op repeating a target id made the old code erase the
wrong element (the successor) and then leave the tombstoned flag
and visible-sequence membership diverged — the erased element
stayed "live" in the flag, corrupting every later index
computation on that list. The new code derives everything from
the visible-sequence scan, so a duplicate target is harmless.

### Regression 2: the patch record grew 40 -> 56 bytes (found by MapPutNew)

The first implementation stored the text fields as three extra
record fields (`count` u64 plus `text_begin`/`text_count` u32),
growing `patch_record` from 40 to 56 bytes. MapPutNew slowed
13–17% (280 → 316 ns/put, reproduced 8/8 alternating runs) even
though map puts never touch the text fields — the mutation hot
path pays for every byte of the record. A bisection build with
the record shrunk back to 40 bytes recovered MapPutNew fully
(276 ns/put). The fix packs the kind-specific payload into one
64-bit `extra` slot (counter delta, delete run length, or
text_begin | text_count << 32), keeping the record at 40 bytes,
with a `static_assert(sizeof(patch_record) == 40)` so a future
growth fails the build instead of silently costing 13%.

Memory and compile time: unchanged in any measurable way — the
op grew by 8 bytes (the `targets` pointer, null for every op
kind except `text_delete`), `sizeof(value)` is still 56, and the
node is still 288 bytes. The wire format version stays 1; saves
without text ops are byte-identical to v0.4.0.

## v0.4.0

v0.4.0 adds one feature — the `take_patches()` change-observation
API (`docs/api.md`) — with no change to the public API otherwise,
no wire format change, and the same convergence rules. The
performance story of this version is a regression found by the
benchmark suite, measured to its mechanism, and redesigned, not a
speedup: the first implementation of patch collection slowed the
mutation hot paths by 45–89%, and the shipped design brings that
down to 0–12% (see below). Numbers are medians of 5 interleaved
full runs (each run is itself the median of 3 repetitions), g++
13.3.0 Release, this machine, same harness as v0.3.0. The v0.3.0
column was re-measured in the same session, not copied from the
v0.3.0 section below.

A note on the noise floor before reading the table: this VM's
shared CPU moves single benchmarks by ±10–15% between runs.
Two rows prove it — `CodecDecode` (+19%) and `LoadDuplicate`
(-9%) — whose code paths v0.4.0 does not touch at all (the codec
and the duplicate-skip are unchanged). Treat any delta inside
±10% as noise unless a focused re-measurement says otherwise;
the focused numbers for the hot paths are given after the table.

### Before / after

| Benchmark | v0.3.0 | v0.4.0 | Change |
|---|---|---|---|
| MapPutNew (20k new keys) | 3.58M ops/s | 3.31M ops/s | -8% |
| MapPutSame (20k overwrites) | 5.78M ops/s | 5.82M ops/s | +1% |
| ListAppend (500, 2k list) | 3.65M ops/s | 3.27M ops/s | -10% |
| ListInsertHead (500) | 2.27M ops/s | 2.20M ops/s | -3% |
| ListInsertMiddle (500) | 176k ops/s | 170k ops/s | -4% |
| ListRemoveHead (500) | 558k ops/s | 585k ops/s | +5% |
| CounterInc (20k) | 6.17M ops/s | 5.79M ops/s | -6% |
| CodecDecode (100k ops) | 11.86M ops/s | 14.06M ops/s | +19% |
| Save (100k ops) | 29.60M ops/s | 29.20M ops/s | -1% |
| LoadFresh (100k ops) | 2.00M ops/s | 1.97M ops/s | -2% |
| LoadDuplicate (100k ops) | 5.26M ops/s | 4.81M ops/s | -9% |
| IncrementalSave (10k new) | 2.76M ops/s | 2.70M ops/s | -2% |
| IncrementalLoad (10k new) | 1.82M ops/s | 1.90M ops/s | +4% |
| Dump (2k list) | 123.8 MiB/s | 113.8 MiB/s | -8% |

Focused re-measurement (6 interleaved rounds of just the named
benchmarks, medians): MapPutNew 5,477 → 5,365 µs (~0%),
CounterInc 3,386 → 3,468 µs (-2%), ListAppend 135.5 → 147 µs
(-9%), ListInsertHead 220.5 → 240.5 µs (-9%), Dump 67.1 → 74.2
µs (-11%). So the hot mutation paths are 0–9% slower for the
feature, not the 45–89% the first implementation cost.

Memory (100,002-op doc): peak RSS after build 44,432 → 48,144 KiB
(+8% — the node grew from 224 to 288 bytes: holder links for the
patch path walk plus the counter's running sum, below); log size
5,488,986 bytes (unchanged — the wire format is identical); peak
RSS after save 53,648 → 57,616 KiB; after load into a second doc
106,896 → 114,832 KiB.

Compile time (clean build, g++ 13.3.0, -j4, Release): library only
5.65 s → 6.50 s (+15%, +0.85 s, median of two clean rebuilds
each). The new code is one translation unit of straightforward
C++; the cost is its size, not templates.

Wire format UNCHANGED, verified against a real v0.3.0 build: the
same 17-op mixed doc (maps, lists, counters, nesting, removals,
two actors) saves byte-identical logs (845 bytes, sha256
8ef6c4743521cf6906c399170b25768f04a5d8424d019e44ce5bf7d683e29ee5)
under both versions, and each version loads the other's bytes
(17 ops, identical dump). The fuzz corpus seeds
`counter_overflow.hex` (the INT64_MIN round-trip case) and
`shuffled.hex` replay identically under both (load → save →
reload → identical dump, plus `save_incremental` with an empty
vector equals `save` byte for byte).

### What changed and why

#### 1. The patch record stores only what the drain cannot recover

The first implementation stored a blob-encoded path plus a copy
of the payload in every record (96 bytes, with a `std::string`
and a variant). A dedicated timing driver showed why that cost
45–89%: not the blob (walk + encode measured ~0 ns/op) but the
`std::vector` reallocation — growing the queue from 0 to 20,000
records move-constructs every record on each doubling, and a
bare-vector micro-benchmark reproduced the exact regression
(188.6 ns/push unreserved, 41.5 ns reserved). The shipped record
is 40 bytes and trivially copyable:

- `op`: the op's id. Kind, key, payload, and the parent chain
  all come from the op log at drain time (`log_` is never erased).
- `delta`: counter_inc only — the change in the clamped counter
  value, computed at apply time (see 2).
- `list_index`: list_insert/list_remove only — the element's
  visible index at apply time. Indices shift as the list
  changes, so they must be captured now.
- `idx_begin`/`idx_count`: a slice of a sidecar vector holding
  the apply-time visible indices of the list-held ancestors of
  the changed node, bottom-up. Map-held ancestors need no entry:
  their keys come from the op log at drain time.

`take_patches()` rebuilds each patch's path by walking the op's
parent chain through the log (a map-held ancestor contributes
its creating op's key, a list-held ancestor contributes the
captured index) and appending the final segment from the op
itself. That reconstruction is the path the change had when it
applied — which is what a consumer applying patches in order
needs, even if a later op has since replaced an ancestor (a
dedicated test covers exactly that case).

Records live in fixed-size 1,024-record blocks, written once and
never moved — a plain vector's doubling copies are gone. A block
allocation that kept the wrong block after a drain returned
stale patches on the second drain; it was caught by the test
suite and fixed (see "Regression test added" below).

#### 2. The counter's running sum is maintained incrementally

`counter_value()` used to iterate the per-actor slots on every
call; the patch delta needed it twice per increment (~33 ns/op,
+20% on CounterInc by itself). The node now carries the exact
128-bit running sum of the slot totals (`sum_hi`/`sum_lo`, the
same representation the old iterating version accumulated), kept
up to date in the one place slots are written. Exact 128-bit
addition is associative, so the incremental sum always equals
the iterated sum regardless of application order — the clamp-once
semantics (and the libFuzzer-found INT64_MIN behaviour) are
unchanged, and `counter_value()` itself is now O(1).

#### 3. Local ops skip the map-link verification in the walk

Recording a patch walks the changed node's holder chain. For a
local op that walk is redundant for map-held ancestors: the op's
target was resolved through the visible tree (`resolve_node` /
`resolve_target` check `removed` and index into `visible_`), so
the chain is provably intact, and map-held ancestors contribute
no index anyway. Local ops therefore skip map steps entirely —
the root node's `entries` table is a cold cache line a root-level
list insert otherwise pays on every op (ListAppend went from
-23% to -9% with this change). Remote ops (load, retry) still
take the full verifying walk.

#### 4. What the feature costs now

One 40-byte record per applied op, written once into a block
(~5 ns), plus the `record_patch` call and, for counters, the
O(1) sum update and two clamps. MapPutNew and CounterInc measure
~0–2% in the focused runs; the two list benches keep ~-9%
(~25 ns/op on appends), which is the record write plus the queue
growth and the call. Dump is -8–11% on a path that records
nothing and touches two nodes — layout noise on a 68 µs
micro-benchmark, same class as the IncrementalSave item below,
not a cost of the feature.

### What was tried and reverted

- **Blob-encoded paths + payload copies (the first
  implementation).** Correct — all 15 patch tests and the mirror
  property passed — but MapPutNew -86%, CounterInc -89%,
  ListAppend -73% (median of 5 interleaved runs). Bisected to
  the vector reallocation, not the encoding (see 1 above).
  Replaced by the minimal record; the blob codec
  (`append_segment` / `decode_path_blob`) was deleted.
- **Hoisting the `since.find` in `save_incremental`.** A
  candidate fix for the IncrementalSave item below: the lookup
  is loop-invariant when all ops share one actor. It helped in
  neither the bench harness nor the dedicated driver (bench
  median 4,566 µs hoisted vs 4,073 µs unhoisted; driver
  2,575–3,043 µs vs 1,989–2,119 µs), so it was reverted — a
  speculative fix for a measurement that does not reproduce.
- **A second `counter_value()` call for the patch delta.** The
  first implementation called it before and after the slot
  update; the running sum (2 above) replaced both calls.

### IncrementalSave (-26% in v0.3.0): investigated, not fixed

The v0.3.0 regression (IncrementalSave 4.02M → 2.97M ops/s,
reproduced at -26.4% at the time) does NOT reproduce in a
dedicated timing driver: at -O2 and at -O3, a driver that builds
the same 100k-op doc, loads it into two peers, adds 10k puts,
and times `save_incremental` shows v0.3.0 *faster* than v0.2.0
(min 2,194 µs vs 2,412 µs at -O3; v0.4.0 2,334 µs, at parity
with v0.3.0). In the bench harness the gap does reproduce
(focused 6-round medians: v0.2.0 2,964 µs, v0.3.0 3,815 µs,
v0.4.0 3,653 µs) — but both harnesses swing ±15–30% between
runs with overlapping distributions, and the code path is
identical across v0.2.0/v0.3.0 (the loop iterates `log_` and
calls `since.find` per op; the encoder is untouched). The
`since.find` hoist above was the one concrete mechanism tried
and it did not move either harness. Finding: no code mechanism
identified; the gap is consistent with translation-unit layout
plus VM noise, not with a change in the code. No speculative fix
shipped; v0.4.0 measures -2% against v0.3.0 on this bench in
the full suite.

### Regression test added

- `Patches.SecondDrainReturnsNewPatches`: the block queue keeps
  its blocks across a drain; the first `patch_push` wrote new
  records into a fresh block while `take_patches()` read from
  block 0, so the second drain returned stale patches. Fails on
  the buggy code (the second drain returns the first patch
  again), passes with the fix. The bug also failed 5 other
  patch tests; all 46 tests pass with it fixed.
- `Patches.PatchPathSurvivesAncestorReplace`: a put at /a/b/c
  is recorded, then a winning concurrent put replaces /a/b
  before the drain; the drained patch must still carry /a/b/c.

### Fuzz

libFuzzer (wrapper clang 18.1.8, ASan) on the new tree: 2 x 60 s,
3,350,702 + 2,711,232 runs, 0 crashes. Corpus replay: all 9
seeds ok, including `counter_overflow.hex` and `shuffled.hex`
(load → save → reload → identical dump).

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
