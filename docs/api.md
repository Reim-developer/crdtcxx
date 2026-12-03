# crdtcxx API

A C++20 CRDT / local-first sync engine. One document type, `crdt::doc`:
a JSON-like tree replicated by an op log. Include the umbrella header:

```cpp
#include <crdtcxx/crdtcxx.hxx>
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
text, no marks, and no movable lists in this version.

Every mutation is an **op** carrying an actor id (a random 64-bit id
per doc instance, never 0) and a Lamport timestamp. Ops are the unit of
sync and persistence. Two replicas that have applied the same set of
ops hold the same visible state, regardless of the order the ops
arrived in. Applying the same op twice is a no-op.

## Threading and errors

`crdt::doc` is single-threaded: the caller synchronizes access. To
share one doc between threads, wrap it in `crdt::sync_doc` (see
below), which locks a mutex around every call. The library does no
I/O and no networking; sync is byte buffers in, byte buffers out.

No `crdt::doc` method throws. Fallible methods return `std::error_code`
(default-constructed means success), and every one of them is
`[[nodiscard]]`: ignoring a returned code is almost always a bug. `value` and `path` are plain value
types. Where a failure means the program is wrong rather than the
input, `crdt::checked_doc` (see below) turns the codes into thrown
`std::system_error`s instead.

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
uniqueness. `doc` is move-only. `doc` is the
default-allocator form of `basic_doc<Alloc>` (see Allocator
policy below); everything in this section applies to every
`basic_doc<Alloc>` unchanged.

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
std::error_code move(const path& list, std::size_t from, std::size_t to);
```

`insert` at `index == size` appends. Indices address the *visible*
list (tombstoned elements excluded).

`move` reorders a list: the visible element at `from` ends at
visible index `to`, carrying its subtree (elements inserted after
it, and any container it holds) with it. `from == to` succeeds
without recording an op. Either index at or past the visible size
is `invalid_argument`; a path that is not a list (text included)
is `type_mismatch`. Concurrent moves of the same element resolve
last-writer-wins by op id, and concurrent moves that form a
position cycle (each element moved behind the other) resolve by a
deterministic cycle break — see Convergence rules. A move never
resurrects a removed element: moving a tombstone updates its
position claim, and it stays invisible. `move` is mirrored in
transactions, `checked_doc`, and `sync_doc` like every other
mutation, and undo restores the element's previous anchor.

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
#include <crdtcxx/crdtcxx.hxx>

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

The transaction exposes the same mutation methods as `doc`
(`put`, `insert`, `remove`, `increment`, `put_counter`,
`make_map`, `make_list`, `make_text`, `insert_counter`,
`make_map_at`, `make_list_at`, `make_text_at`, `insert_text`,
`delete_text`, `move`), each staging the op without applying
it. A staging call returns a `tx_chain`, which converts to
the call's `std::error_code` — `if (tx.put(...))` and
error_code assignments behave as they always have — and
chains into the next staging call or `commit()`:
`tx.put(...).put(...).commit()` is one expression.
`commit()` applies all staged ops as one atomic group:

```cpp
std::error_code commit();  // all staged ops, or none of them
```

Semantics:

- **Local atomicity.** If any staged op fails validation at commit
  time, the whole commit fails and the doc is unchanged — a save
  taken before and after a failed commit is byte-identical.
  Staging rejects bad paths and wrong types, but commit
  re-validates everything against the doc state at commit time,
  because direct `doc` mutations may have happened between
  staging and commit. Lamport timestamps are assigned at commit
  time, in staging order.
- **Staging failure poisons.** The first staging call that
  fails (a bad path, a wrong type) poisons the transaction:
  later staging calls stage nothing and report that first
  error, and `commit()` applies nothing and returns it. A
  chain therefore never commits a prefix of itself past a
  failure. (Before 0.15.0 a failed staging call was silently
  skipped and the rest committed.)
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

Wire: each member op is a normal op record plus a group marker
(group Lamport and size) before its kind byte, inside the
record its hash covers. Members chain onto each other like any
other ops of the actor. See the Binary format section below.

Example (verified against the real binary — the output below is
what this program prints):

```cpp
#include <crdtcxx/crdtcxx.hxx>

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

### Fluent editing (`editor`)

`doc.edit()` returns an `editor`: chainable mirrors of every
mutating method, for building a document in one expression.
Each call applies immediately, exactly like the doc method it
mirrors, and returns the editor. The first failure is
recorded — later calls apply nothing — and `done()` returns
that first error. A chain never applies a prefix of itself
past a failure, and the error is never hidden.

```cpp
editor edit();                       // on basic_doc<Alloc>
std::error_code editor::done();      // first error, or success
```

The editor is a facade, not a transaction: ops apply one by
one as the chain runs, undo grouping stays with explicit
transactions, and calling doc methods directly while an
editor is alive is ordinary doc use. The editor must not
outlive its doc. `sync_doc.edit()` returns the same editor
locking per call; `checked_doc` mutating methods return the
checked_doc itself, so checked chains read the same way and
throw at the failing call. Transaction staging chains into
`commit()` (see Transactions above).

Example (verified against the real binary — the output below
is what this program prints):

```cpp
#include <crdtcxx/crdtcxx.hxx>

#include <cstdio>
#include <string>

namespace {

std::string dump_of(crdt::doc& d) {
    std::string out;
    if (d.dump(out)) return "<dump failed>";
    return out;
}

}  // namespace

int main() {
    // Editor: one chain builds a small document.
    crdt::doc d(1);
    const std::error_code ec =
        d.edit()
            .make_map({}, "user")
            .put({"user"}, "name", crdt::value{std::string{"ada"}})
            .make_list({}, "tags")
            .insert({"tags"}, 0, crdt::value{std::string{"crdt"}})
            .done();
    if (ec) {
        std::printf("editor chain failed\n");
        return 1;
    }
    std::printf("after editor chain: %s\n", dump_of(d).c_str());

    // A chain that fails stops there: the put after the bad
    // path never applies, and done() says why.
    const std::error_code bad =
        d.edit()
            .put({"user"}, "age", crdt::value{std::int64_t{36}})
            .put({"missing"}, "x", crdt::value{std::int64_t{1}})
            .put({"user"}, "city", crdt::value{std::string{"hue"}})
            .done();
    std::printf("failing chain error: %s\n",
                bad ? "not_found (expected)" : "none (unexpected)");
    std::printf("after failing chain: %s\n", dump_of(d).c_str());

    // Transaction: staging chains into commit(). A staging
    // failure poisons the transaction, so this commit
    // applies nothing — not even the first put.
    auto tx = d.begin_transaction();
    const std::error_code tec =
        tx.put({"user"}, "city", crdt::value{std::string{"hue"}})
            .put({"missing"}, "y", crdt::value{std::int64_t{2}})
            .commit();
    std::printf("poisoned commit error: %s\n",
                tec ? "not_found (expected)" : "none (unexpected)");
    std::printf("after poisoned commit: %s\n", dump_of(d).c_str());

    // checked_doc: the same shape, throwing instead.
    crdt::checked_doc c(2);
    c.make_map({}, "cfg")
        .put({"cfg"}, "level", crdt::value{std::int64_t{3}})
        .put_counter({}, "hits")
        .increment({"hits"}, 2);
    std::printf("checked chain: %s\n", c.dump().c_str());
    return 0;
}
```

```
after editor chain: {"tags":["crdt"],"user":{"name":"ada"}}
failing chain error: not_found (expected)
after failing chain: {"tags":["crdt"],"user":{"age":36,"name":"ada"}}
poisoned commit error: not_found (expected)
after poisoned commit: {"tags":["crdt"],"user":{"age":36,"name":"ada"}}
checked chain: {"cfg":{"level":3},"hits":counter(2)}
```

### Undo and redo

`undo()` and `redo()` are local, per-doc operations: the undo and
redo stacks live in this doc instance only and are never synced.
`undo()` appends inverse ops to the op log — it never deletes
history — so peers see ordinary ops, and sync, save/load and
patches work unchanged.

```cpp
std::error_code undo();
std::error_code redo();
bool can_undo() const noexcept;
bool can_redo() const noexcept;
```

Semantics:

- **One step.** One undo step is one local op, or one committed
  transaction group (a group undoes as a whole, never half). Only
  this doc's own ops are undoable — a remote op is never undone by
  my undo().
- **Guard rule.** Each member of a step is inverted only if the
  current visible state still reflects that op's effect. If a peer
  has since changed the same spot, the member is skipped and the
  peer's edit is never clobbered. If at least one member inverted,
  the step moves to the redo stack (redo re-applies the inverted
  members, under the same rule, in original order); if none
  inverted, `undo()` returns `nothing_to_undo` and the step is
  dropped.
- **Identity.** Undoing a list remove restores the element with its
  original identity, so a peer's concurrent edit inside the removed
  subtree reappears. Undoing a make_map/make_list/make_text removes
  the container, unless it has gained any children (then the member
  is skipped). Undoing a text insert deletes only my run's
  characters, by id; undoing a text delete re-inserts the stored run
  at its original anchor. A counter inverse restores the pre-image
  value, not the negated delta, which saturating clamping breaks.
- **Local stacks.** Any new local mutation clears the redo stack;
  remote ops applied by `load()` do not. `load_snapshot()` and
  `compact()` clear both stacks: the snapshot is a new base, and the
  pruned log cannot invert. `undo()` and `redo()` while a
  transaction is open return `transaction_open`.
- **Patches.** No new `patch_kind` values: undo/redo effects drain
  through the existing `take_patches()` as individual patches.

Wire: undo and redo ops are ordinary ops in the log, chained
like any others; an undo of a list or map remove carries a
restore op. See the Binary format section below.

Example (verified against the real binary — the output below is
what this program prints):

```cpp
#include <crdtcxx/crdtcxx.hxx>

#include <cstdio>
#include <string>
#include <vector>

namespace {

using crdt::path_segment;

crdt::path k(const char* a) { return {path_segment::key_of(a)}; }

const char* err_name(const std::error_code& ec) {
    if (!ec) return "ok";
    return ec.message().c_str();
}

void show(const char* who, crdt::doc& d) {
    std::string out;
    (void)d.dump(out);
    std::printf("%s: %s\n", who, out.c_str());
}

}  // namespace

int main() {
    crdt::doc alice(1);
    (void)alice.put({}, "x", crdt::value{std::int64_t{1}});
    show("alice after put", alice);
    std::printf("undo: %s\n", err_name(alice.undo()));
    show("alice after undo", alice);
    std::printf("redo: %s\n", err_name(alice.redo()));
    show("alice after redo", alice);

    // A peer's concurrent put wins, so Carol's undo is skipped.
    crdt::doc carol(1);
    crdt::doc dave(2);
    (void)carol.put({}, "x", crdt::value{std::int64_t{1}});
    (void)dave.put({}, "x", crdt::value{std::int64_t{2}});
    std::vector<std::uint8_t> bytes;
    (void)carol.save(bytes);
    (void)dave.load(bytes);
    (void)dave.save(bytes);
    (void)carol.load(bytes);
    show("carol after sync", carol);
    std::printf("undo: %s\n", err_name(carol.undo()));
    show("carol after undo", carol);
    return 0;
}
```

```
alice after put: {"x":1}
undo: ok
alice after undo: {}
redo: ok
alice after redo: {"x":1}
carol after sync: {"x":2}
undo: nothing to undo
carol after undo: {"x":2}
```

### Sync and persistence

```cpp
// One actor's sync position: the Lamport of its latest applied
// op, and that op's integrity hash. A hash of 0 means
// "unspecified" (a hand-built frontier may name only a Lamport).
struct chain_head {
    std::uint64_t lamport = 0;
    std::uint64_t hash = 0;
    bool operator==(const chain_head&) const = default;
};
using state_vector = std::map<std::uint64_t, chain_head>;

// actor -> its chain head.
std::error_code state_vector(crdt::state_vector& out) const;
// Serialize the whole op log.
std::error_code save(std::vector<std::uint8_t>& out) const;
// Serialize the ops the peer (at `since`) does not have yet.
std::error_code save_incremental(
    const crdt::state_vector& since,
    std::vector<std::uint8_t>& out) const;
// Apply serialized ops.
std::error_code load(const std::uint8_t* data, std::size_t size);
std::error_code load(const std::vector<std::uint8_t>& bytes);
```

Ops chain per actor: each op names its actor's previous op (by
Lamport and by hash) and applies only on top of it, so a chain
head also certifies that every earlier op from that actor is
reflected in the doc. The hash pins the head op's identity: two
docs can agree on a Lamport while holding different ops there (a
corrupted or forked stream), and the hash tells them apart. Two
docs with equal state vectors hold the same ops.

Typical sync: A asks B for B's state vector, B replies with
`save_incremental(A's vector)`, A calls `load` on the bytes. The
reply contains exactly the ops A has not seen. If A's head for
some actor is not on B's chain — the streams forked, e.g.
through corruption — `save_incremental` returns
`needs_snapshot` instead: a snapshot exchange (below) repairs
the divergence.

`load` is idempotent (loading the same bytes twice changes nothing)
and order-independent (ops arriving before their dependencies are
buffered and retried on every `load`). Bytes that fail to decode
return `bad_data` and leave the doc unchanged. A stream that
decodes but carries a malformed op — one that forks its actor's
chain, or a different op under an id the doc already holds —
also returns `bad_data`; the malformed op is dropped and the
stream's other ops still apply, so the doc may have changed.
Ops whose dependencies never arrive stay pending; they do not
block the ops that can apply.

Persistence is the same mechanism: `save` writes the whole log,
`load` restores it.

### Snapshots and compaction

The log only grows: every op stays in it forever. A long-lived
doc therefore snapshots its applied state and prunes the log
below a frontier every peer has passed.

```cpp
// Serialize the current applied state: the materialized node
// graph plus the state-vector frontier. Pending (not yet
// applicable) ops are not in a snapshot.
std::error_code snapshot(std::vector<std::uint8_t>& out) const;
// Replace this doc's state with the snapshot's, atomically: on
// success the doc holds exactly the snapshotted visible state
// and frontier, its op log is empty, and pending is cleared.
// Malformed bytes return bad_data and change nothing.
std::error_code load_snapshot(const std::uint8_t* data, std::size_t size);
std::error_code load_snapshot(const std::vector<std::uint8_t>& bytes);
// Prune the op log and tombstoned nodes below `stable_frontier`.
// The app asserts every peer has applied everything at or below
// the frontier. Returns invalid_argument and prunes nothing if
// any entry is beyond this doc's state vector for that actor
// (including an actor this doc has never seen). A transaction
// group is pruned only if every member is below the frontier;
// a group straddling it stays whole. Compacting an
// already-compacted doc is a no-op success.
std::error_code compact(
    const crdt::state_vector& stable_frontier);
```

`compact` verifies each frontier entry against the actor's
chain: the Lamport must be a position on the chain, and a
nonzero hash must match the op at that position; anything else
returns `invalid_argument` and prunes nothing. A hash of 0
names only the Lamport and is accepted on the Lamport alone.

`save_incremental(since)` gains one behavior: if `since` is
behind the pruned frontier (some actor's `since` value is below
the frontier compacted to), it returns `needs_snapshot` and
writes nothing. The app then sends `snapshot()` instead, and
the peer recovers with `load_snapshot` and keeps syncing
incrementally from the snapshot's frontier. `save()` after
compaction writes the pruned log only. An op arriving with an
id at or below the pruned frontier is ignored as a duplicate
(already reflected in the state), never buffered in pending —
except a member of a group this doc is still holding, or an op
a pending op depends on, whose effect is provably not in the
state yet. Compaction does not reduce the live doc's observed
memory — the arena never shrinks. To reclaim memory, load a
snapshot into a fresh doc instead; see `docs/performance.md`.

Compaction drops undrained patches for pruned ops: drain with
`take_patches()` before compacting if you need them. A snapshot
never cuts a transaction group: the groups in the log are
complete, and the snapshot materializes their effects. A
snapshot taken while a transaction is open sees the pre-transaction
state, like any other read. A snapshot is smaller than the log
when the log dwarfs the state (many overwrites and removes);
on a tiny doc it can be larger — see `docs/performance.md`.
Snapshot bytes written by this version require a reader of
this version or later; an older reader rejects them with a
clean `bad_data`. Snapshots written by older versions still
load.

```cpp
#include <crdtcxx/crdtcxx.hxx>

#include <cstdio>
#include <map>
#include <string>
#include <vector>

namespace {

crdt::path k(const char* key) { return {crdt::path_segment::key_of(key)}; }

void show(const char* label, crdt::doc& d) {
    std::string out;
    if (d.dump(out)) return;
    std::printf("%s: %s\n", label, out.c_str());
}

crdt::state_vector vec(crdt::doc& d) {
    crdt::state_vector out;
    if (d.state_vector(out)) return {};
    return out;
}

const char* err_name(const std::error_code& ec) {
    if (!ec) return "ok";
    if (ec == crdt::make_error_code(crdt::errc::needs_snapshot))
        return "needs_snapshot";
    return "error";
}

}  // namespace

int main() {
    crdt::doc alice(1), bob(2);
    (void)alice.put({}, "title", crdt::value{"Shopping"});
    (void)alice.make_list({}, "items");
    (void)alice.insert(k("items"), 0, crdt::value{std::int64_t{3}});
    (void)alice.put_counter({}, "views");
    (void)alice.increment(k("views"), 5);
    // bob syncs from the full log.
    std::vector<std::uint8_t> bytes;
    if (alice.save(bytes)) return 1;
    if (bob.load(bytes)) return 1;
    show("bob after sync", bob);
    std::printf("alice log: %zu ops, save %zu bytes\n", alice.op_count(),
                bytes.size());
    // alice compacts below the frontier both have passed.
    if (alice.compact(vec(alice))) return 1;
    std::printf("alice after compact: %zu ops\n", alice.op_count());
    std::vector<std::uint8_t> pruned;
    if (alice.save(pruned)) return 1;
    std::printf("alice pruned save: %zu bytes\n", pruned.size());
    // carol is a fresh peer, behind the pruned frontier.
    crdt::doc carol(3);
    std::vector<std::uint8_t> inc;
    std::printf("incremental to carol: %s\n",
                err_name(alice.save_incremental(vec(carol), inc)));
    // carol recovers with a snapshot, then keeps syncing incrementally.
    std::vector<std::uint8_t> snap;
    if (alice.snapshot(snap)) return 1;
    std::printf("snapshot: %zu bytes\n", snap.size());
    if (carol.load_snapshot(snap)) return 1;
    show("carol after snapshot", carol);
    (void)alice.put({}, "extra", crdt::value{std::int64_t{1}});
    if (alice.save_incremental(vec(carol), inc)) return 1;
    if (carol.load(inc)) return 1;
    show("carol after incremental", carol);
    show("alice end", alice);
    return 0;
}
```

```
bob after sync: {"items":[3],"title":"Shopping","views":counter(5)}
alice log: 5 ops, save 378 bytes
alice after compact: 0 ops
alice pruned save: 10 bytes
incremental to carol: needs_snapshot
snapshot: 447 bytes
carol after snapshot: {"items":[3],"title":"Shopping","views":counter(5)}
carol after incremental: {"extra":1,"items":[3],"title":"Shopping","views":counter(5)}
alice end: {"extra":1,"items":[3],"title":"Shopping","views":counter(5)}
```

Note the snapshot (447 bytes) is larger than the save (378 bytes)
here: this doc has five ops and almost no churn, so the
materialized graph costs more than the log. The snapshot wins
when the log dwarfs the state — on the churn doc in
`docs/performance.md` (99,002 ops, 100 keys and 1,000 surviving
list elements) the snapshot is 1,204,136 bytes against a
7,552,144-byte save.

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
    move,          // a list element changed position; from_index/to_index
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
    std::size_t from_index = 0;  // move only: visible index before
    std::size_t to_index = 0;    // move only: visible index after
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

A `move` patch's target is the list itself, and `from_index` /
`to_index` are visible indices at apply time: removing the element
at `from_index` and inserting it at `to_index` reproduces the new
order. One move op can emit several move patches — when the moved
element carries a subtree, or a cycle break reshuffles a ring,
each relocated visible element gets its own patch — and applying
them in order still reproduces the visible sequence exactly. A
move that loses (a concurrent move with a higher op id already
placed the element) or lands where the element already visibly
sits emits no patch.

Example (verified against the real binary — the output below is
what this program prints):

```cpp
#include <crdtcxx/crdtcxx.hxx>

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

## `crdt::checked_doc` (fail-fast layer)

`crdt::doc` reports every failure as a `std::error_code`. That is the
right convention where failure is routine input — bytes from a peer
or disk, where `bad_data` is expected. Where a failure means the
program itself is wrong (a mutation against a path the program
built), checking a code after every call is noise. The checked layer
is the opt-in alternative; the core is unchanged and still never
throws.

- `crdt::must(ec)` throws `std::system_error(ec)` when `ec` is an
  error, and does nothing on success.
- `crdt::checked_call(f, args...)` calls an error-code-returning
  callable and throws on failure.
- `crdt::checked_doc` mirrors `doc`: mutations return `void`, reads
  return their result by value (`get` returns a `value`, `dump` a
  `std::string`, `save`/`save_incremental`/`snapshot` a byte vector,
  `state_vector` a map, `take_patches` a patch vector), and every
  failure throws `std::system_error` carrying the code.
  `begin_transaction()` returns a `checked_transaction` whose
  staging methods and `commit()` throw the same way.
- `undo()`/`redo()` throw `nothing_to_undo`/`nothing_to_redo` on an
  empty stack; check `can_undo()`/`can_redo()` first when an empty
  stack is expected.
- `raw()` hands back the wrapped `doc` (or `transaction`) for the
  calls that need the code itself — feeding it untrusted bytes, for
  instance.

```cpp
crdt::checked_doc notes(1);
notes.make_list({}, "notes");
notes.insert({"notes"}, 0, "first");
std::string text = notes.dump();  // throws only if the doc is broken

// Untrusted bytes: keep the code.
if (std::error_code ec = notes.raw().load(peer_bytes)) {
    // handle bad_data locally
}
```

The sync and persistence methods of `doc` (`save`,
`save_incremental`, `load`, `snapshot`, `load_snapshot`, `compact`)
and `transaction::commit()` are `[[nodiscard]]`: discarding their
result loses data silently, so the compiler warns.

## `crdt::sync_doc` (thread-safe wrapper)

`crdt::sync_doc` wraps a `doc` with a mutex and locks it for every
call, so any mix of threads may mutate, read, sync, and snapshot one
shared doc. Methods mirror `doc`'s, including the `error_code`
convention and the `[[nodiscard]]` set.

- `begin_transaction()` returns a `sync_transaction` that holds the
  lock until it commits or is destroyed, so its staged ops apply
  against a state no other thread is changing. Other threads block
  meanwhile; keep transactions short.
- `with_lock(f)` runs `f(doc&)` under the lock for compound
  operations that must be atomic (read-modify-write). Inside `f`,
  use the doc it is handed: the mutex is not recursive, and calling
  the `sync_doc`'s own methods there deadlocks.
- `sync_doc` is move-only; a move locks the source.

```cpp
crdt::sync_doc shared(1);
crdt::must(shared.put_counter({}, "visits"));
// From any number of threads:
crdt::must(shared.increment({"visits"}, 1));
```

## Allocator policy (`basic_doc<Alloc>`)

`crdt::doc` is `basic_doc<std::allocator<std::byte>>`. A
`basic_doc<Alloc>` runs the same implementation with its bulk
storage allocated through `Alloc`:

```cpp
template <class Alloc = std::allocator<std::byte>>
class basic_doc {
public:
    basic_doc();
    explicit basic_doc(std::uint64_t actor_id);
    explicit basic_doc(const Alloc& alloc);
    basic_doc(std::uint64_t actor_id, const Alloc& alloc);
    allocator_type get_allocator() const;
    // ... every doc method, forwarded unchanged
};
using doc = basic_doc<>;
```

`checked_doc` and `sync_doc` are the same shape
(`basic_checked_doc<Alloc>`, `basic_sync_doc<Alloc>`, with
the plain names as the default-allocator aliases), and
`sync_session` accepts any `basic_doc<Alloc>` or
`basic_sync_doc<Alloc>` — sessions between differently
allocated docs converge like any others, since saved bytes
do not depend on the allocator.

The allocator is rebound to `std::byte` and wrapped for
alignment, so any allocator works, including
`std::pmr::polymorphic_allocator`. What it covers: the arena
blocks holding nodes and list elements, and the op-log
blocks — the doc's large, long-lived allocations, freed
together at destruction. What it does not cover: container
internals inside those objects (map buckets, strings,
vectors), patch records, and values returned to the caller,
which stay on the global allocator.

Moving a `basic_doc` moves its allocator with it; blocks
allocated before the move are freed through the moved-to
allocator, which must therefore be able to release them
(true for stateless allocators, for allocators that compare
equal after a move, and for resource-backed allocators
sharing one resource).

The pool shape fits a doc well — bulk storage is long-lived
and freed together:

```cpp
pool_state pool;
crdt::basic_doc<pool_allocator<std::byte>> d(
    1, pool_allocator<std::byte>(&pool));
```

See `examples/allocator.cxx` for a complete pool allocator.

## Build options

Two CMake options exclude subsystems at build time:

- `CRDTCXX_NO_TEXT` — the text API (`make_text`,
  `insert_text`, …) is absent, and text ops and snapshot
  text nodes are rejected with `errc::bad_data`.
- `CRDTCXX_NO_COUNTER` — the counter API (`put_counter`,
  `increment`, …) is absent, with the same rejection for
  counter ops and snapshot counter nodes.

A toggled build therefore fails cleanly on a full build's
bytes instead of misreading them; map/list traffic is
unaffected. The compile definitions are `PUBLIC`, so CMake
consumers see the same API the library was built with.
Building the project itself with a toggle on replaces the
main test suite (which exercises the excluded APIs) with
toggle boundary tests and builds only the examples that
use the remaining subsystems.

## `crdt::sync_session` (convergence over your transport)

Syncing two docs by hand means exchanging state vectors, sending
incremental updates, falling back to a snapshot when the peer is
behind a compaction, and repeating until both vectors agree and
nothing is pending. `crdt::sync_session` owns that loop; the app
owns the wire. The library still does no I/O: a session consumes
and produces whole messages as byte buffers, and the app moves
them however it likes.

```cpp
crdt::doc alice(1), bob(2);
if (alice.put({}, "note", crdt::value{"hello"})) return 1;

crdt::sync_session sa(alice), sb(bob);
if (sa.start() || sb.start()) return 1;
std::vector<std::uint8_t> msg;
while (!sa.converged() || !sb.converged()) {
    while (sa.take_outgoing(msg))
        if (sb.deliver(msg)) return 1;   // in real code: send msg
    while (sb.take_outgoing(msg))
        if (sa.deliver(msg)) return 1;   // in real code: send msg
}
// Both docs now hold the same applied state.
```

- `start()` queues a hello announcing the doc's state vector.
  Call it once to begin; call it again to re-announce after a
  lost message or a reconnect.
- `take_outgoing(out)` takes the next queued message for the
  app to send; it returns `false` when nothing is queued. It
  refreshes the queue first, so local edits since the last call
  are picked up here.
- `deliver(bytes)` feeds one message received from the peer and
  queues any replies. Malformed bytes return `bad_data` and
  leave the session usable.
- `converged()` is true when both state vectors agree and no op
  is pending. Vector agreement includes the chain-head hashes,
  so a peer whose stream forked (corruption) does not read as
  converged: the session falls back to a snapshot exchange,
  which repairs the fork. A converged session stays usable:
  local edits make it false again, and the next
  `take_outgoing()` queues what the peer needs.

Delivery may duplicate or reorder messages; both are tolerated.
A lost message stalls the exchange until the next `start()`
re-announce, which resends whatever the peer still needs —
including the snapshot fallback when the peer is behind a
compaction. Messages are opaque and must be delivered whole;
both peers must run crdtcxx (the session protocol is not a
public wire format).

A session is single-threaded, like the doc it wraps, and the
doc must outlive it. `sync_session(sync_doc&)` locks the
`sync_doc` for every call, so the pump may run on a different
thread than the app's edits. Like `doc`, no session method
throws: allocation failure is `errc::no_memory`
(`take_outgoing()` and `converged()` report it as `false`).

For a blocking transport, `crdt::run_sync(session, transport)`
drives one side to convergence: the app supplies `send` and
`receive` callbacks that move one whole message each, and
`run_sync` returns when the session converges or the first
error surfaces. Both peers run it (or pump their sessions
themselves).

## `crdt::presence` (ephemeral peer state)

Cursors, selections, and "online" flags should not live in the
document forever. `presence` is the ephemeral counterpart: each
peer owns a small key/value table (scalar values only), broadcasts
its whole table on every change, and receivers expire entries a
TTL after delivery. Nothing is persisted or merged into the op
log. The caller supplies the clock (`now_ms` on every call), so
the library never reads a wall clock and expiry is receiver-local
— peers need no synchronized clocks.

```cpp
#include <crdtcxx/crdtcxx.hxx>

#include <cstdio>
#include <vector>

int main() {
    crdt::presence ann(1), bob(2);
    if (ann.set("cursor", crdt::value{120}, 0, 5000)) return 1;

    // Ship ann's queued update to bob over any transport.
    std::vector<std::uint8_t> msg;
    if (!ann.take_outgoing(msg)) return 1;
    if (bob.deliver(msg, 100)) return 1;

    std::vector<crdt::presence_entry> seen;
    if (bob.entries(200, seen)) return 1;
    for (const crdt::presence_entry& e : seen)
        std::printf("peer %llu %s\n",
                    static_cast<unsigned long long>(e.peer),
                    e.key.c_str());
    // At t=5100 the entry has expired (delivered at 100 + 5000).
    if (bob.entries(5100, seen)) return 1;
    std::printf("entries at 5100: %zu\n", seen.size());
    return seen.empty() ? 0 : 1;
}
```

Like `sync_session`, presence is a pump over byte buffers:
`set()` / `remove()` / `announce()` / `leave()` queue one
outgoing message, `take_outgoing()` hands queued messages to the
app, and `deliver()` applies one received message. One difference
from the session pump: `take_outgoing()` *appends* one message to
the output vector (clear it between calls to take one message at
a time), because presence messages are small and often batched
onto a shared transport buffer.

```cpp
struct presence_entry {
    std::uint64_t peer;
    std::string key;
    value val;  // scalar
};

class presence {
public:
    presence();                             // random peer id
    explicit presence(std::uint64_t self_id);
    std::uint64_t self_id() const noexcept;

    std::error_code set(const std::string& key, const value& v,
                        std::int64_t now_ms, std::int64_t ttl_ms);
    std::error_code remove(const std::string& key, std::int64_t now_ms);
    std::error_code announce(std::int64_t now_ms);  // heartbeat
    std::error_code leave(std::int64_t now_ms);
    bool take_outgoing(std::vector<std::uint8_t>& out);  // appends
    std::error_code deliver(const std::uint8_t* data, std::size_t size,
                            std::int64_t now_ms);
    std::error_code entries(std::int64_t now_ms,
                            std::vector<presence_entry>& out) const;
    std::error_code peers(std::int64_t now_ms,
                          std::vector<std::uint64_t>& out) const;
};
```

Merge rules: each message carries a per-peer sequence number;
a receiver keeps, per peer, the highest-sequence table it has
seen, so duplicated or reordered delivery is harmless and a lost
message heals at the next `announce()`. Entries from an update
expire at delivery time plus the update's TTL. `leave()` drops
the peer immediately instead of waiting for expiry; a later
`set()` revives it (the sequence keeps rising). `set()` with a
container or counter value is `type_mismatch`; a malformed
message is `bad_data` and changes nothing; a message naming the
receiver's own peer id is ignored, so a transport that echoes a
broadcast back cannot shadow the local table. `entries()` includes
the caller's own unexpired entries, sorted by `(peer, key)`;
`peers()` lists every peer holding at least one.

Wire format: the first byte is the kind — 16 for an update
(peer, sequence, TTL, then key/value entries), 17 for a leave.
The kinds are disjoint from `sync_session`'s (1–4), so one
transport can carry both and demux on the first byte. Presence
is single-threaded, like `doc`; there is no `sync_presence`
wrapper. See `examples/presence.cxx`.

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
    std::string key;
    std::size_t index = 0;
    bool is_index = false;
    std::size_t key_hash;  // resolution hash of key (see below)
    static path_segment key_of(std::string k);
    static path_segment index_of(std::size_t i);
    void rehash() noexcept;
};
class path;  // a sequence of path_segment, vector-like
```

The empty path is the root map. A `path` keeps up to four
segments inline (no allocation) and spills to the heap
beyond that; its interface is the vector subset call sites
use (iterators, `operator[]`, `push_back`, `size`, equality,
range and initializer-list construction). Each key segment
carries its resolution hash, computed at construction, so
resolving a path never re-hashes a key. `key_hash` is
derived state: assigning `key` directly invalidates it —
build a fresh segment or call `rehash()` after mutating
`key` by hand.

## Convergence rules

- **Map key**: last-writer-wins by op id `(Lamport, actor)` — the
  higher id wins; a remove is a tombstone with its own op id, so a
  remove wins over an older put and loses to a newer one. A put that
  loses still creates its node in the document's history (later ops
  may reference it); only the visible entry follows the winner.
- **List**: each element holds a position claim — an anchor element
  (or the head) plus the stamp of the op that set it. An insert
  claims its insert predecessor with its own id as the stamp; a
  move re-claims the element behind a new anchor, and the claim
  with the higher op id wins. Siblings under one anchor are
  ordered by claim stamp, descending, so concurrent inserts and
  moves at the same position have a deterministic order. Claims
  can form a cycle (A behind B, B behind A); within a cycle the
  element with the smallest claim stamp is treated as anchored at
  the head, which breaks the ring identically on every peer. A
  remove tombstones the element; a remove wins only if it observed
  the element (an op that never saw the element cannot remove it),
  and a move never resurrects a tombstone.
- **Counter**: each actor keeps its own slot (its running total).
  Merge takes the max per slot; the value is the exact sum of the
  slots, clamped once to the int64 range. Increments from different
  actors add up; increments from the same actor keep only the latest total.

## Binary format

`save` / `save_incremental` produce an op log: magic `CRDT`, version
`u16 = 3`, op count `u32`, then one record per op (Lamport `u64`,
actor `u64`, predecessor Lamport `u64`, predecessor hash `u64`,
kind `u8`, then kind fields, then the record's hash `u64`).
All integers little-endian. The predecessor is the same actor's
previous op (Lamport 0 and hash 0 for its first): ops chain per
actor, and an op applies only on top of its actor's exact chain
head — predecessor Lamport and hash both matching. A predecessor
above the head means an op is still missing (the op buffers); a
predecessor below the head, or at the head's Lamport with a
different hash, means the stream forked, and the op is dropped
as malformed. The record hash covers every preceding record
byte, so a flipped byte fails at decode instead of applying as
a different op. The hashes are corruption detection, not
authenticity: they catch damaged bytes and accidental forks,
not a peer that deliberately forges a consistent chain. The
decoder is bounds-checked; any truncation, unknown tag,
trailing byte, repeated op id, predecessor at or above its
op's Lamport, or record hash mismatch is a clean `bad_data`
error, never a crash.

Wire compatibility: version 1 saves (written by v0.9.0 and earlier)
and version 2 saves (v0.10.0–v0.11.0) still load; their ops carry
no record hash (version 1 ops carry no predecessor either), and
the hashes are computed from the decoded fields. A re-saved
version 1 op keeps its unchained status (an all-ones predecessor
Lamport in the record): it applies in dependency order, exactly
as it did from the version 1 bytes, so a legacy doc's own save
always reloads. A version 3
save needs a v0.12.0+ reader: an older decoder rejects it with a
clean `bad_data` error and leaves the doc unchanged — it never
silently drops ops or corrupts state.

A snapshot is a separate format: magic `CRDS`, version `u16 = 7`,
then the frontier (actor, Lamport, and chain-head hash per
entry), the pruned node id set, and the materialized graph
(husk nodes carry their retained interiors and a husk flag;
list elements carry their position claims), then a hash of
every preceding byte, verified before parsing — a corrupted
snapshot is a clean `bad_data` and changes nothing. Versions
1–6 still load; snapshots before version 7 carry no position
claims, so their elements load claiming their insert positions.
Version 7 bytes require a v0.14.0+ reader; older readers reject
them with a clean `bad_data` and leave the doc unchanged. A
snapshot never cuts a transaction group.

The move op is a new record kind in the version 3 stream:
readers before v0.14.0 reject a stream containing one with
`bad_data`, so a document with moves does not sync to an older
peer until it upgrades. See `docs/stability.md` for the full
compatibility contract.

## Limits

- The log grows until compacted: `save` always writes the whole
  (pruned) log; `save_incremental` is the way to send less, and
  `snapshot` + `compact` are the way to shrink it.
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
- A transaction re-validates its staged ops at commit time, so a
  100-op transaction costs more than 100 single ops (see
  docs/performance.md). A transaction must not outlive its doc, and
  there is no read-your-writes: reads inside a transaction see the
  pre-transaction state.
