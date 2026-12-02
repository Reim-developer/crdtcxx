// Patches: observe what the visible tree actually changed, via
// take_patches(). Both local mutations and remote ops applied by
// load() are reported here, each patch exactly once, in apply
// order — a drain clears the queue.
//
// A patch describes a VISIBLE change: a losing LWW put, a remove
// of a missing element, or a duplicate op produces no patch at all.
#include <crdtcxx/crdtcxx.hxx>

#include <cstdio>
#include <string>
#include <vector>

namespace {

using crdt::path_segment;

crdt::path k(const char* a) { return {path_segment::key_of(a)}; }

const char* kind_name(crdt::patch_kind k) {
    switch (k) {
        case crdt::patch_kind::put: return "put";
        case crdt::patch_kind::make_map: return "make_map";
        case crdt::patch_kind::make_list: return "make_list";
        case crdt::patch_kind::make_counter: return "make_counter";
        case crdt::patch_kind::make_text: return "make_text";
        case crdt::patch_kind::insert: return "insert";
        case crdt::patch_kind::remove: return "remove";
        case crdt::patch_kind::move: return "move";
        case crdt::patch_kind::counter_inc: return "counter_inc";
        case crdt::patch_kind::text_insert: return "text_insert";
        case crdt::patch_kind::text_delete: return "text_delete";
    }
    return "?";
}

bool check(const std::error_code& ec, const char* what) {
    if (ec) {
        std::fprintf(stderr, "patches: %s failed: %s\n", what,
                     ec.message().c_str());
        return false;
    }
    return true;
}

bool show_patches(const char* who, crdt::doc& d) {
    std::vector<crdt::patch> patches;
    if (!check(d.take_patches(patches), "take_patches")) return false;
    std::printf("%s: %zu patch(es)\n", who, patches.size());
    for (const crdt::patch& p : patches) {
        std::printf("  %s at", kind_name(p.kind));
        for (const crdt::path_segment& s : p.target) {
            if (s.is_index) {
                std::printf("[%zu]", s.index);
            } else {
                std::printf("/%s", s.key.c_str());
            }
        }
        if (p.kind == crdt::patch_kind::counter_inc) {
            std::printf(" delta %+lld", static_cast<long long>(p.delta));
        }
        if (p.kind == crdt::patch_kind::text_delete) {
            std::printf(" length %zu", p.length);
        }
        if (p.kind == crdt::patch_kind::move) {
            std::printf(" %zu -> %zu", p.from_index, p.to_index);
        }
        std::printf("\n");
    }
    return true;
}

}  // namespace

int main() {
    crdt::doc alice(1), bob(2);

    if (!check(alice.put({}, "title", crdt::value{"Shopping"}), "put")) return 1;
    if (!check(alice.make_list({}, "items"), "make_list")) return 1;
    if (!check(alice.insert(k("items"), 0, crdt::value{"milk"}), "insert")) return 1;
    if (!check(alice.put_counter({}, "views"), "put_counter")) return 1;
    if (!check(alice.increment(k("views"), 3), "increment")) return 1;
    if (!show_patches("alice (local edits)", alice)) return 1;

    // A second drain with no intervening change is empty.
    if (!show_patches("alice (no change)", alice)) return 1;

    // Bob loads Alice's log: the same changes drain on his side as
    // remote patches.
    std::vector<std::uint8_t> bytes;
    if (!check(alice.save(bytes), "save")) return 1;
    if (!check(bob.load(bytes), "load")) return 1;
    if (!show_patches("bob (remote edits)", bob)) return 1;

    // No visible change, no patch: removing a missing key fails with
    // not_found (and changes nothing), and re-putting the same value
    // is silent.
    if (alice.remove(k("nope")) !=
        crdt::make_error_code(crdt::errc::not_found)) {
        std::fprintf(stderr,
                     "patches: remove of missing key did not fail "
                     "with not_found\n");
        return 1;
    }
    if (!check(alice.put({}, "title", crdt::value{"Shopping"}), "put")) return 1;
    if (!show_patches("alice (no-op edits)", alice)) return 1;
    return 0;
}
