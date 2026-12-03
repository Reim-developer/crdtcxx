# Stability and compatibility

What a consumer can rely on, and what may still change.
crdtcxx is pre-1.0: minor versions may break the API, and
each such break is called out in the release notes. The
contracts below are the ones held stable on purpose; 1.0.0
will freeze them (additive changes only in 1.x).

## Binary formats

- **Op streams** (`save`, `save_incremental`, `load`): a
  stream carries a format version. Every release reads
  streams written by all earlier 0.x releases back to the
  first public format (wire v1) and writes the current
  version (wire v3, hash-chained records). A stream naming
  an operation kind the reader does not know is rejected
  whole with `bad_data` — so a document containing list
  moves (introduced in 0.14.0) does not load on 0.13 or
  earlier. Incremental sync degrades the same way: an older
  peer rejects an update carrying a newer op kind and must
  upgrade to converge.
- **Snapshots** (`snapshot`, `load_snapshot`): every
  release reads snapshots back to v1 and writes the current
  version (v7 since 0.14.0, which persists list position
  claims). An older reader rejects a newer snapshot
  version with `bad_data`. Snapshots from v6 and earlier
  carry no position claims; their lists load with each
  element's claim at its insert position, exactly the order
  those snapshots were written from.
- **Sync-session messages**: kinds 1–4. A message with an
  unknown kind is `bad_data`. **Presence messages**: kinds
  16 (update) and 17 (leave), disjoint from the session
  kinds so one transport can demux on the first byte.
- The hash chain and snapshot integrity hash are
  corruption detection (FNV-1a), not authentication. Treat
  both formats as trusted-peer input: they are hardened
  against malformed bytes, not against a peer forging
  another actor's ops.

## Text and values

- **`dump()`** produces a canonical text form of the
  visible tree: maps sorted by key, strings JSON-escaped,
  counters rendered `counter(N)`, text rendered as a
  string. It is a debugging and comparison form, not JSON
  (the counter form is not valid JSON) and not a
  persistence format; its exact rendering may gain detail
  in a minor release, but two converged documents always
  dump byte-identically.
- **`errc` values** are numerically stable: existing codes
  never change number or meaning; new codes are appended.
- **`patch` records** are an in-memory observation stream,
  not a wire format; new `patch_kind` values may appear in
  minor releases, and consumers must ignore kinds they do
  not handle.

## API conventions

These hold across the whole public API and are part of the
1.0 freeze:

- No `doc`, `sync_session`, or `presence` method throws;
  fallible methods are `[[nodiscard]]` and return
  `std::error_code`. Allocation failure is `no_memory`.
  (`checked_doc` is the deliberate exception: it throws
  `std::system_error` carrying the same codes.)
- Error semantics are uniform: a path that does not
  resolve is `not_found`; a path resolving to the wrong
  node kind is `type_mismatch`; an out-of-range index or a
  malformed argument is `invalid_argument`; bytes that do
  not decode are `bad_data`. Two documented asymmetries:
  `insert` accepts `index == size` (append) while `move`
  requires both indices to name existing elements, and
  `remove` of a missing key or element succeeds (it records
  a tombstone) while `get` of one is `not_found`.
- A mutating call that fails changes nothing. `load` and
  `load_snapshot` apply what they can and report the first
  error; a `bad_data` load leaves the document usable.
- Fluent chains never apply past a failure: an `editor`
  chain stops at its first error (`done()` returns it), and
  a transaction's first staging failure poisons it —
  `commit()` applies nothing and returns that error. The
  poison rule replaced the pre-0.15.0 behavior of silently
  skipping a failed staging call; it is the one deliberate
  behavior change in 0.15.0, made because a chain that
  commits a prefix of itself past a failure hides the
  failure from the caller.
- `path` is a small-buffer sequence type with a
  vector-like interface, not a `std::vector` alias (changed
  in 0.15.0). Code that named `std::vector<path_segment>`
  for a path, or relied on vector-specific members beyond
  the documented interface, must adjust; construction,
  iteration, indexing, and equality are unchanged.
  `path_segment::key_hash` is derived state (see the API
  docs).
- Builds with `CRDTCXX_NO_TEXT` / `CRDTCXX_NO_COUNTER`
  reject the excluded subsystem's ops and snapshot nodes
  with `bad_data`. A toggled build and a full build
  therefore do not converge on documents using the
  excluded subsystem; they converge on all others.
- `doc` and `presence` are single-threaded; `sync_doc` is
  the thread-safe wrapper. Neither reads a wall clock:
  presence takes the caller's `now_ms`.

## What may change before 1.0

- Public types and method signatures, with the break
  named in the release notes.
- The written wire/snapshot version (readers keep reading
  every earlier version).
- `dump()` rendering details, benchmarked performance
  characteristics, and internal limits.

## What 1.0 will promise

From 1.0.0: the public API is frozen (1.x is additive
only), every 1.x release reads every earlier 1.x stream
and snapshot, `errc` numbers and the error semantics
above hold, and converged documents dump identically.
