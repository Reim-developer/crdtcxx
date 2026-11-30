# crdtcxx API

A C++20 CRDT / local-first sync engine. One document type, `crdt::doc`:
a JSON-like tree replicated by an op log. Include the umbrella header:

```cpp
#include "crdtcxx/crdtcxx.hxx"
```

## Model

A document is a tree. The root is a map. Each node is one of:

- **map** — string keys to values (last-writer-wins per key);
- **list** — an ordered sequence of values (RGA: inserts carry a unique
  element id, so concurrent inserts at the same position get a
  deterministic order and no element is lost);
- **counter** — a PN-counter (per-actor slots; merge takes the max per
  slot, the value is the sum);
- **scalar** — null, bool, int64, double, or string.

Text is a list of characters through the same RGA. There is no rich
text, no marks, and no movable lists in v0.1.0.

Every mutation is an **op** carrying an actor id (a random 64-bit id
per doc instance, never 0) and a Lamport timestamp. Ops are the unit of
sync and persistence. Two replicas that have applied the same set of
ops hold the same visible state, regardless of the order the ops
arrived in. Applying the same op twice is a no-op.

## Threading and errors

The library is single-threaded: the caller synchronizes access. It does
no I/O and no networking; sync is byte buffers in, byte buffers out.

No `crdt::doc` method throws. Fallible methods return `std::error_code`
(default-constructed means success). `value` and `path` are plain value
types.

| `crdt::errc` | Meaning |
| --- | --- |
| `invalid_argument` | bad path, bad index, wrong value kind |
| `not_found` | path does not resolve in the visible tree |
| `type_mismatch` | operation on a node of the wrong kind |
| `bad_data` | malformed serialized bytes |
| `no_memory` | allocation failure |
| `internal_error` | unexpected internal failure (a bug) |
| `transaction_open` | a transaction is already open on this doc |

## `crdt::doc`

```cpp
doc();                              // random actor id (never 0)
explicit doc(std::uint64_t actor_id);  // deterministic id, for tests
```

Actor ids must be unique per live doc instance; two live docs sharing
an actor id will corrupt each other's counter state. The
deterministic constructor exists for tests — the caller owns
uniqueness. `doc` is move-only.

```cpp
std::uint64_t actor_id() const noexcept;
std::uint64_t clock() const noexcept;      // Lamport clock (>= every lamport in the log)
std::size_t op_count() const noexcept;     // applied ops in the log
std::size_t pending_count() const noexcept;  // received ops waiting on a dependency
```

### Reads

```cpp
std::error_code get(const path& target, value& out) const;
std::error_code dump(std::string& out) const;  // canonical text form, for tests/debugging
```

`get` returns a snapshot of the visible subtree at `target` (the empty
path is the root). `dump` is deterministic: the same state always
produces the same bytes (sorted map keys, counters as `counter(N)`).

### Mutations

Each mutation creates one op, applies it locally, and appends it to the
log. `parent` must resolve to a map (put family) or a list (insert
family) in the visible tree.

```cpp
// Scalars only (null/bool/int/double/string). Containers and counters
// have their own ops; passing one returns invalid_argument.
std::error_code put(const path& parent, const std::string& key, const value& scalar);
std::error_code insert(const path& parent, std::size_t index, const value& scalar);
std::error_code put_counter(const path& parent, const std::string& key);
std::error_code make_map(const path& parent, const std::string& key);
std::error_code make_list(const path& parent, const std::string& key);
std::error_code make_text(const path& parent, const std::string& key);
std::error_code insert_counter(const path& parent, std::size_t index);
std::error_code make_map_at(const path& parent, std::size_t index);
std::error_code make_list_at(const path& parent, std::size_t index);
std::error_code make_text_at(const path& parent, std::size_t index);
std::error_code remove(const path& target);  // not the root
std::error_code increment(const path& target, std::int64_t delta);  // may be negative
```

`insert` at `index == size` appends. Indices address the *visible*
list (tombstoned elements excluded).

### Text (per-character collaborative text)

A plain string is a scalar: two peers editing the same string merge
by last-writer-wins, and the loser loses the whole string. A text
node is a string whose characters merge individually, using the same
RGA machinery as a list (each character is an element; the node
reads back as a plain string via `get()`/`dump()` — there is no new
`value` kind, and `sizeof(value)` is unchanged):

```cpp
// Create a text node (an empty string) in a map / list.
std::error_code make_text(const path& parent, const std::string& key);
std::error_code make_text_at(const path& parent, std::size_t index);
// Insert a whole run as ONE op; delete a range as ONE op.
std::error_code insert_text(const path& target, std::size_t index,
                            std::string_view run);
std::error_code delete_text(const path& target, std::size_t index,
                            std::size_t length);
```

Indices and lengths are **Unicode scalar values (code points)** over
UTF-8 storage — never byte indices. Inserting at a code-point
boundary can never split a multi-byte sequence: `"a😀b"` has 3 code
points, so index 1 is between `a` and the emoji and index 2 is
between the emoji and `b`. `insert_text` rejects invalid UTF-8
(overlong encodings, surrogates, truncated sequences, stray
continuation bytes, values above U+10FFFF) with `invalid_argument`
and applies nothing. A delete running past the end is clamped to
the text that remains; an index past the end is `invalid_argument`.
Inserting into a non-text node (a plain string scalar, a map, a
list) is `type_mismatch`, and inserting a list element or a map
value into a text node is the same — a text node holds characters
only. Empty inserts and empty deletes succeed and create no op.
Kind transitions work both ways: `put` replaces a text node with a
scalar, `make_text` replaces a scalar with a text node, `remove`
deletes the whole node.

Concurrent inserts at the same position both survive, in a
deterministic order (by op id); a delete tombstones only the
character ids that existed when it was created, so an insert
concurrent with a delete of a range it was not in survives — the
standard RGA semantics, shared with lists.

Example (verified against the real binary — the output below is
what this program prints):

```cpp
#include "crdtcxx/crdtcxx.hxx"

#include <cstdio>
#include <string>
#include <vector>

namespace {

const char* kind_name(crdt::patch_kind k) {
    switch (k) {
        case crdt::patch_kind::put: return "put";
        case crdt::patch_kind::make_map: return "make_map";
        case crdt::patch_kind::make_list: return "make_list";
        case crdt::patch_kind::make_counter: return "make_counter";
        case crdt::patch_kind::make_text: return "make_text";
        case crdt::patch_kind::insert: return "insert";
        case crdt::patch_kind::remove: return "remove";
        case crdt::patch_kind::counter_inc: return "counter_inc";
        case crdt::patch_kind::text_insert: return "text_insert";
        case crdt::patch_kind::text_delete: return "text_delete";
    }
    return "?";
}

void show(const char* label, crdt::doc& d) {
    std::string out;
    (void)d.dump(out);
    std::printf("%s: %s\n", label, out.c_str());
}

void show_patches(const char* label, crdt::doc& d) {
    std::vector<crdt::patch> patches;
    (void)d.take_patches(patches);
    std::printf("%s: %zu patch(es)\n", label, patches.size());
    for (const auto& p : patches) {
        std::string path;
        for (const auto& seg : p.target) {
            if (seg.is_index) {
                path += "[" + std::to_string(seg.index) + "]";
            } else {
                path += "/";
                path += seg.key;
            }
        }
        std::string value;
        if (p.new_value.type() == crdt::value::kind::string)
            value = std::get<std::string>(p.new_value.data);
        std::printf("  %-12s %-10s len=%zu value='%s'\n",
                    kind_name(p.kind), path.c_str(), p.length,
                    value.c_str());
    }
}

}  // namespace

int main() {
    crdt::doc alice(1), bob(2);
    const crdt::path body = {crdt::path_segment::key_of("body")};
    (void)alice.make_text({}, "body");
    (void)alice.insert_text(body, 0, "hello");
    std::vector<std::uint8_t> bytes;
    (void)alice.save(bytes);
    (void)bob.load(bytes);
    show("after sync", bob);

    // Concurrent typing at the same position: both survive.
    (void)alice.insert_text(body, 5, " world");
    (void)bob.insert_text(body, 5, ",");
    std::vector<std::uint8_t> a_bytes, b_bytes;
    (void)alice.save(a_bytes);
    (void)bob.save(b_bytes);
    (void)alice.load(b_bytes);
    (void)bob.load(a_bytes);
    show("alice converged", alice);
    show("bob converged", bob);

    // Delete one character (the comma) and read the patches.
    (void)alice.delete_text(body, 5, 1);
    show("alice after delete", alice);
    show_patches("alice patches", alice);

    // Code-point indices: Vietnamese and emoji are one index each.
    const crdt::path vn = {crdt::path_segment::key_of("vn")};
    (void)alice.make_text({}, "vn");
    (void)alice.insert_text(vn, 0, "Tiếng Việt 😀");
    (void)alice.insert_text(vn, 6, "!");
    show("vietnamese", alice);
    (void)alice.delete_text(vn, 12, 1);  // the emoji is index 12
    show("emoji deleted", alice);
    return 0;
}
```

```
after sync: {"body":"hello"}
alice converged: {"body":"hello, world"}
bob converged: {"body":"hello, world"}
alice after delete: {"body":"hello world"}
alice patches: 5 patch(es)
  make_text    /body      len=0 value=''
  text_insert  /body[0]   len=0 value='hello'
  text_insert  /body[5]   len=0 value=' world'
  text_insert  /body[5]   len=0 value=','
  text_delete  /body[5]   len=1 value=''
vietnamese: {"body":"hello world","vn":"Ti\u00e1\u00ba\u00bfng !Vi\u00e1\u00bb\u0087t \u00f0\u009f\u0098\u0080"}
emoji deleted: {"body":"hello world","vn":"Ti\u00e1\u00ba\u00bfng !Vi\u00e1\u00bb\u0087t "}
```

(The dump escapes non-ASCII as `\uXXXX`; the strings themselves
are plain UTF-8.) Note the drain covers everything since the doc
was created — `alice` never drained before — and the concurrent
inserts appear as two separate `text_insert` patches at the same
index, in apply order.

### Transactions (atomic multi-op groups)

A single op is already atomic, but a change that spans several ops
— rename a key and move its value, create a list and fill it,
bump a counter and write a log line — is not: a peer that has
received the first op but not the second sees a half-applied
change, and a local failure halfway leaves the doc inconsistent.
A transaction stages several mutations and applies them as ONE
atomic group, locally and on every peer:

```cpp
// Begin a transaction. The transaction is move-only, like doc;
// there is no other way to make one.
crdt::transaction begin_transaction();
```

The transaction exposes the same fourteen mutation methods as
`doc` (`put`, `insert`, `remove`, `increment`, `put_counter`,
`make_map`, `make_list`, `make_text`, `insert_counter`,
`make_map_at`, `make_list_at`, `make_text_at`, `insert_text`,
`delete_text`), each returning `std::error_code` and staging the
op without applying it. `commit()` applies all staged ops as one
atomic group:

```cpp
std::error_code commit();  // all staged ops, or none of them
```

Semantics:

- **Local atomicity.** If any staged op fails validation at commit
  time, the whole commit fails and the doc is unchanged — a save
  taken before and after a failed commit is byte-identical.
  Staging validates cheaply (bad paths, wrong types), but commit
  re-validates everything against the doc state at commit time,
  because direct `doc` mutations may have happened between
  staging and commit. Lamport timestamps are assigned at commit
  time, in staging order.
- **No read-your-writes.** Reads (`get`/`dump`) on the doc while a
  transaction is open see the pre-transaction state. A
  transaction has no read-your-writes.
- **Empty commit.** An empty transaction commits successfully and
  creates no op.
- **Discard.** Destroying a transaction without commit discards it,
  as does a failed commit. A transaction must not outlive its doc
  (holding one after the doc is destroyed is a caller bug, same as
  holding a path after remove).
- **No nesting.** `begin_transaction()` while one is open returns a
  transaction whose every method returns `errc::transaction_open`
  (value 7).
- **Peer atomicity.** A peer that has received only part of a group
  observes nothing of it — no visible change, no patches — until
  every member has arrived, then the whole group applies at once.
  This holds for full saves, incremental saves, out-of-order
  delivery, and duplicate delivery. Group order on a peer is
  staging order; two concurrent transactions converge
  deterministically under the same rules as single ops
  (LWW/RGA/counter).
- **Patches.** No new `patch_kind` values: a transaction's effects
  drain through the existing `take_patches()` as individual
  patches in member order. One drain can contain a whole group —
  and a UI may apply the drain as one refresh.

Wire: each member op is a normal op plus group identity. The group
id is the first member's op id — no new id space, and every replica
can derive it from the first member it sees. On the wire a grouped
op carries a kind byte `7` (`k_op_grouped`), then the group Lamport
(`u64`), then the group size (`u32`), then the real kind byte and
fields: 13 bytes per member op. The format version stays 1, and a
save containing no transaction is byte-identical to the save the
previous version would have written — old readers load it fine. A
save containing a transaction is NOT readable by v0.5.0 or earlier:
the old decoder rejects the unknown kind byte `7` with a clean
`bad_data` error and leaves the doc unchanged (empty dump, empty
state vector) — an honest break, not a silent one. See the Binary
format section below.

Example (verified against the real binary — the output below is
what this program prints):

```cpp
#include "crdtcxx/crdtcxx.hxx"

#include <cstdio>
#include <string>
#include <vector>

namespace {

crdt::path k(const char* key) { return {crdt::path_segment::key_of(key)}; }

void show(const char* label, crdt::doc& d) {
    std::string out;
    if (d.dump(out)) return;
    std::printf("%s: %s\n", label, out.c_str());
}

const char* err_name(const std::error_code& ec) {
    if (!ec) return "ok";
    if (ec == crdt::make_error_code(crdt::errc::not_found)) return "not_found";
    if (ec == crdt::make_error_code(crdt::errc::transaction_open))
        return "transaction_open";
    return "error";
}

void show_patches(const char* label, crdt::doc& d) {
    std::vector<crdt::patch> patches;
    if (d.take_patches(patches)) return;
    std::printf("%s: %zu patch(es)\n", label, patches.size());
    for (const auto& p : patches) {
        const char* kind = "?";
        switch (p.kind) {
            case crdt::patch_kind::put: kind = "put"; break;
            case crdt::patch_kind::make_list: kind = "make_list"; break;
            case crdt::patch_kind::make_counter: kind = "make_counter"; break;
            case crdt::patch_kind::insert: kind = "insert"; break;
            case crdt::patch_kind::counter_inc: kind = "counter_inc"; break;
            default: break;
        }
        std::string path;
        for (const auto& seg : p.target) {
            if (seg.is_index) {
                path += "[" + std::to_string(seg.index) + "]";
            } else {
                path += "/";
                path += seg.key;
            }
        }
        std::printf("  %-13s %-12s delta=%lld\n", kind,
                    path.empty() ? "/" : path.c_str(), (long long)p.delta);
    }
}

}  // namespace

int main() {
    crdt::doc alice(1), bob(2);
    (void)alice.put({}, "title", crdt::value{"Shopping"});
    show("alice start", alice);

    // One transaction: five ops, applied as a group or not at all.
    {
        auto tx = alice.begin_transaction();
        (void)tx.put({}, "author", crdt::value{"Reim"});
        (void)tx.make_list({}, "lines");
        (void)tx.insert(k("lines"), 0, crdt::value{"milk"});
        (void)tx.put_counter({}, "views");
        (void)tx.increment(k("views"), 3);
        show("alice during tx", alice);  // reads see pre-tx state
        std::printf("commit: %s\n", err_name(tx.commit()));
    }
    show("alice after commit", alice);

    // A peer that has only part of the group sees nothing of it.
    std::vector<std::uint8_t> suffix;
    if (alice.save_incremental({{1, 2}}, suffix)) return 1;
    if (bob.load(suffix)) return 1;
    std::printf("bob partial: pending=%zu\n", bob.pending_count());
    show("bob partial", bob);
    show_patches("bob partial patches", bob);
    std::vector<std::uint8_t> bytes;
    if (alice.save(bytes)) return 1;
    if (bob.load(bytes)) return 1;
    show("bob after full", bob);
    show_patches("bob patches", bob);

    // A failed commit changes nothing: the staged remove targets a
    // key a direct mutation removed first, so the whole commit
    // fails and the staged put never applies.
    {
        auto tx = alice.begin_transaction();
        (void)tx.put({}, "x", crdt::value{std::int64_t{1}});
        (void)tx.remove(k("title"));
        (void)alice.remove(k("title"));  // direct mutation first
        std::printf("failed commit: %s\n", err_name(tx.commit()));
    }
    show("alice after failed commit", alice);

    // No nested transactions: the second begin returns a dead
    // transaction whose every method reports transaction_open.
    {
        auto tx = alice.begin_transaction();
        auto nested = alice.begin_transaction();
        std::printf("nested begin: %s\n",
                    err_name(nested.put({}, "y", crdt::value{std::int64_t{2}})));
    }
    show("alice end", alice);
    return 0;
}
```

```
alice start: {"title":"Shopping"}
alice during tx: {"title":"Shopping"}
commit: ok
alice after commit: {"author":"Reim","lines":["milk"],"title":"Shopping","views":counter(3)}
bob partial: pending=4
bob partial: {}
bob partial patches: 0 patch(es)
bob after full: {"author":"Reim","lines":["milk"],"title":"Shopping","views":counter(3)}
bob patches: 6 patch(es)
  put           /title       delta=0
  put           /author      delta=0
  make_list     /lines       delta=0
  insert        /lines[0]    delta=0
  make_counter  /views       delta=0
  counter_inc   /views       delta=3
failed commit: not_found
alice after failed commit: {"author":"Reim","lines":["milk"],"views":counter(3)}
nested begin: transaction_open
alice end: {"author":"Reim","lines":["milk"],"views":counter(3)}
```

Note `bob`'s drain is 6 patches, not 5: the single `put` of
`title` (op 1) plus the group's five patches in member order — a
drain can mix single ops and a whole group. And the failed commit
removed nothing the direct mutation had not already removed: the
staged `put` of `x` never applied, so `x` never appears.

### Sync and persistence

```cpp
// actor -> highest Lamport applied from that actor.
std::error_code state_vector(std::map<std::uint64_t, std::uint64_t>& out) const;
// Serialize the whole op log.
std::error_code save(std::vector<std::uint8_t>& out) const;
// Serialize the ops the peer (at `since`) does not have yet.
std::error_code save_incremental(
    const std::map<std::uint64_t, std::uint64_t>& since,
    std::vector<std::uint8_t>& out) const;
// Apply serialized ops.
std::error_code load(const std::uint8_t* data, std::size_t size);
std::error_code load(const std::vector<std::uint8_t>& bytes);
```

Typical sync: A asks B for B's state vector, B replies with
`save_incremental(A's vector)`, A calls `load` on the bytes. The
reply contains exactly the ops A has not seen.

`load` is idempotent (loading the same bytes twice changes nothing)
and order-independent (ops arriving before their dependencies are
buffered in `pending_` and retried on every `load`). Malformed bytes
return `bad_data` and leave the doc unchanged. Ops whose dependencies
never arrive stay pending; they do not block the ops that can apply.

Persistence is the same mechanism: `save` writes the whole log,
`load` restores it. There is no snapshot or compaction in v0.1.0.

### Change observation (`take_patches`)

`load()` returns only an error code, so after syncing an app has no
idea what changed — it would have to dump the whole doc and diff it
itself. `take_patches()` reports what the visible tree actually
changed, as a drain:

```cpp
enum class patch_kind {
    put,           // map key set to a scalar; new_value is the scalar
    make_map,      // a map appeared; new_value is an empty map
    make_list,     // a list appeared; new_value is an empty list
    make_counter,  // a counter appeared; new_value is counter(0)
    make_text,     // a text node appeared; new_value is ""
    insert,        // a scalar was inserted into a list; new_value is it
    remove,        // a map key or list element disappeared
    counter_inc,   // a counter changed; delta is the signed change
    text_insert,   // a run was inserted into a text node; new_value
                   // is only this run's slice of the inserted text
    text_delete    // a run was deleted from a text node; length is
                   // the number of code points removed
};

struct patch {
    patch_kind kind = patch_kind::put;
    path target;  // full path from the root to the changed node
    value new_value;  // put/insert/make_*/text_insert: the new value
    std::int64_t delta = 0;  // counter_inc only: signed change in value
    std::size_t length = 0;  // text_delete only: code points removed
    bool operator==(const patch&) const = default;
};

// Drain the visible-effect patches accumulated since the last drain,
// in apply order.
std::error_code take_patches(std::vector<patch>& out);
```

Patches are visible-effect only, not op echoes: a losing LWW put,
a remove of a missing or already-removed element, a duplicate op,
an increment that leaves the counter's clamped value unchanged, and
any op landing in an orphaned subtree produce NO patch. A winning
put carrying a scalar identical to the one already visible is also
silent. Both local mutations and remote ops applied by `load()` are
reported through this one drain, and only here — a patch is never
reported twice. Draining clears the queue; a second drain with no
intervening change returns an empty vector. Undrained patches are
retained (one small record per applied op), so drain regularly in a
long-lived process.

List indices are the visible indices at the moment the change
applied, so a consumer that applies the patches in order to its own
view of the tree — starting from the state before the drained batch
— reproduces the document's visible state exactly. `make_*` at a
list-index target means "insert a new empty container/counter at
this index", not replace. `counter_inc` carries the signed change
in the clamped counter value (`delta`), not the op's raw increment:
an increment that saturates at `INT64_MAX` reports only the change
that actually happened, and one that changes nothing reports no
patch at all.

Example (verified against the real binary — the output below is
what this program prints):

```cpp
#include "crdtcxx/crdtcxx.hxx"

#include <cstdio>
#include <string>
#include <vector>

namespace {

const char* kind_name(crdt::patch_kind k) {
    switch (k) {
        case crdt::patch_kind::put: return "put";
        case crdt::patch_kind::make_map: return "make_map";
        case crdt::patch_kind::make_list: return "make_list";
        case crdt::patch_kind::make_counter: return "make_counter";
        case crdt::patch_kind::insert: return "insert";
        case crdt::patch_kind::remove: return "remove";
        case crdt::patch_kind::counter_inc: return "counter_inc";
    }
    return "?";
}

std::string show_path(const crdt::path& p) {
    std::string out;
    for (const auto& seg : p) {
        if (seg.is_index) {
            out += "[" + std::to_string(seg.index) + "]";
        } else {
            out += "/";
            out += seg.key;
        }
    }
    return out.empty() ? "/" : out;
}

void show(const char* label, const std::vector<crdt::patch>& patches) {
    std::printf("%s: %zu patch(es)\n", label, patches.size());
    for (const auto& p : patches)
        std::printf("  %-13s %-12s delta=%lld\n", kind_name(p.kind),
                    show_path(p.target).c_str(), (long long)p.delta);
}

}  // namespace

int main() {
    crdt::doc alice(1), bob(2);
    std::vector<crdt::patch> patches;

    (void)alice.put({}, "title", crdt::value{"Shopping"});
    (void)alice.make_list({}, "lines");
    const crdt::path lines = {crdt::path_segment::key_of("lines")};
    (void)alice.insert(lines, 0, crdt::value{"milk"});
    (void)alice.put_counter({}, "views");
    (void)alice.increment({crdt::path_segment::key_of("views")}, 3);
    (void)alice.put({}, "title", crdt::value{"Shopping"});  // same value: silent
    if (alice.take_patches(patches)) return 1;
    show("alice local", patches);

    if (alice.take_patches(patches)) return 1;
    show("alice second drain", patches);

    std::vector<std::uint8_t> bytes;
    if (alice.save(bytes)) return 1;
    if (bob.load(bytes)) return 1;
    if (bob.take_patches(patches)) return 1;
    show("bob remote", patches);

    (void)alice.remove({crdt::path_segment::key_of("title")});
    if (alice.take_patches(patches)) return 1;
    show("alice remove", patches);
    return 0;
}
```

```
alice local: 5 patch(es)
  put           /title       delta=0
  make_list     /lines       delta=0
  insert        /lines[0]    delta=0
  make_counter  /views       delta=0
  counter_inc   /views       delta=3
alice second drain: 0 patch(es)
bob remote: 5 patch(es)
  put           /title       delta=0
  make_list     /lines       delta=0
  insert        /lines[0]    delta=0
  make_counter  /views       delta=0
  counter_inc   /views       delta=3
alice remove: 1 patch(es)
  remove        /title       delta=0
```

Note the second `put` of `"Shopping"` produced no patch: the
visible tree did not change. And `bob` reports exactly the patches
`alice` reported — the same visible changes, seen from the remote
side.

## `crdt::value` and `crdt::path`

```cpp
struct value {
    using list = std::vector<value>;
    using map = std::map<std::string, value>;
    // null, bool, int64, double, string, counter_value, map, list
    std::variant<std::monostate, bool, std::int64_t, double,
                 std::string, counter_value, map, list> data;
    value();                    // null
    value(bool); value(int); value(std::int64_t);
    value(float); value(double);
    value(const char*); value(std::string);
    value(counter_value); value(map); value(list);
    static value counter(std::int64_t v);
    kind type() const noexcept;  // null/boolean/integer/real/string/counter/map/list
};
```

A counter is a distinct type (`counter_value`), never confused with a
plain integer. Note: unsigned integer literals are ambiguous between
the `int` and `int64_t` constructors — use plain ints or `int64_t`.

```cpp
struct path_segment {
    static path_segment key_of(std::string k);
    static path_segment index_of(std::size_t i);
};
using path = std::vector<path_segment>;
```

The empty path is the root map.

## Convergence rules

- **Map key**: last-writer-wins by op id `(Lamport, actor)` — the
  higher id wins; a remove is a tombstone with its own op id, so a
  remove wins over an older put and loses to a newer one. A put that
  loses still creates its node in the document's history (later ops
  may reference it); only the visible entry follows the winner.
- **List**: each element's parent is the element it was inserted after
  (or the head). Siblings are ordered by element id, descending, so
  concurrent inserts at the same position have a deterministic order.
  A remove tombstones the element; a remove wins only if it observed
  the element (an op that never saw the element cannot remove it).
- **Counter**: each actor keeps its own slot (its running total).
  Merge takes the max per slot; the value is the exact sum of the
  slots, clamped once to the int64 range. Increments from different
  actors add up; increments from the same actor keep only the latest total.

## Binary format

`save` / `save_incremental` produce an op log: magic `CRDT`, version
`u16 = 1`, op count `u32`, then one record per op (Lamport `u64`,
actor `u64`, kind `u8`, then kind fields). All integers little-endian.
The decoder is bounds-checked; any truncation, unknown tag, trailing
byte, or repeated op id is a clean `bad_data` error, never a crash.
Op ids are unique by construction, so a repeated id means a corrupt
log.

Wire compatibility: the format version stays 1, and a v0.6.0 save
that contains no transaction is byte-identical to the save v0.5.0
would have written for the same ops — old readers load it fine.
A save that contains a transaction (grouped ops carry kind byte 7,
then the group Lamport `u64` and the group size `u32`, 13 bytes
per member op) is NOT readable by v0.5.0 or earlier: the old
decoder rejects the unknown kind byte with a clean `bad_data`
error and leaves the doc unchanged (empty dump, empty state
vector) — it never silently drops the group or corrupts state.
This is an honest break, not a silent one: if you persist saves
across versions, a save written by v0.6.0 after any transaction
requires a v0.6.0+ reader. A save that contains text ops (new op
kinds 5/6, payload tag 8) is likewise NOT readable by v0.4.0 or
earlier, as in v0.5.0.

## Limits (v0.6.0)

- No snapshot/compaction: the log only grows. `save` always writes
  the whole log; `save_incremental` is the way to send less.
- List operations maintain the visible sequence incrementally
  (v0.2.0); appends are O(1), middle inserts walk the ancestor chain.
- Text inserts are one op per run (a paste is one op, not one per
  character). A range delete is linear in the text size (one scan
  of the visible sequence plus one erase per run); deleting the
  same range repeatedly is not quadratic — see docs/performance.md.
- A text node is stored as one RGA element per code point, so a
  10,000-character text holds 10,000 elements plus their op log
  entries; the run itself is stored once, in the op's payload.
- No sockets, no threads, no I/O: the caller owns transport, storage,
  and synchronization.
- A transaction stages its ops on a scratch copy of the doc (built
  once, on first staging) and re-validates at commit time, so a
  100-op transaction costs more than 100 single ops (see
  docs/performance.md) — the price of atomicity. A transaction
  must not outlive its doc, and there is no read-your-writes:
  reads inside a transaction see the pre-transaction state.
