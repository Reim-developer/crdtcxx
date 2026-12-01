// Basic document: a shopping note built from a map, a list, scalars,
// and a counter, then printed with dump().
//
// Shows the core shape of the API: mutations take a parent path
// ({} is the root map), put/insert carry scalars only, containers
// and counters have their own ops, and dump() prints the canonical
// text form of the visible tree.
#include <crdtcxx/crdtcxx.hxx>

#include <cstdio>
#include <string>

namespace {

using crdt::path_segment;

crdt::path k(const char* a) { return {path_segment::key_of(a)}; }

bool check(const std::error_code& ec, const char* what) {
    if (ec) {
        std::fprintf(stderr, "basic: %s failed: %s\n", what,
                     ec.message().c_str());
        return false;
    }
    return true;
}

}  // namespace

int main() {
    crdt::doc d;

    // Scalars go through put; the list and the counter need their
    // own ops (make_list, put_counter).
    if (!check(d.put({}, "title", crdt::value{"Shopping"}), "put title")) return 1;
    if (!check(d.make_list({}, "items"), "make_list")) return 1;
    if (!check(d.insert(k("items"), 0, crdt::value{std::int64_t{3}}), "insert")) return 1;
    if (!check(d.insert(k("items"), 1, crdt::value{"bread"}), "insert")) return 1;
    if (!check(d.put_counter({}, "views"), "put_counter")) return 1;
    if (!check(d.increment(k("views"), 5), "increment")) return 1;

    std::string out;
    if (!check(d.dump(out), "dump")) return 1;
    std::printf("%s\n", out.c_str());  // {"items":[3,"bread"],"title":"Shopping","views":counter(5)}

    // Reads: get() takes a full path from the root.
    crdt::value title;
    if (!check(d.get(k("title"), title), "get title")) return 1;
    std::printf("title: %s\n", std::get<std::string>(title.data).c_str());
    return 0;
}
