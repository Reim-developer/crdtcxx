// Lists: ordered elements with visible indices. Insert at any
// index (index == size appends), remove by index, and watch the
// later elements shift down.
//
// Indices address the VISIBLE list: tombstoned (removed) elements
// are excluded, so after a remove the element that followed takes
// the removed one's index.
#include <crdtcxx/crdtcxx.hxx>

#include <cstdio>
#include <string>

namespace {

using crdt::path_segment;

crdt::path k(const char* a) { return {path_segment::key_of(a)}; }
crdt::path at(const char* a, std::size_t i) {
    return {path_segment::key_of(a), path_segment::index_of(i)};
}

bool check(const std::error_code& ec, const char* what) {
    if (ec) {
        std::fprintf(stderr, "list: %s failed: %s\n", what,
                     ec.message().c_str());
        return false;
    }
    return true;
}

bool show(crdt::doc& d) {
    std::string out;
    if (!check(d.dump(out), "dump")) return false;
    std::printf("%s\n", out.c_str());
    return true;
}

}  // namespace

int main() {
    crdt::doc d;

    if (!check(d.make_list({}, "queue"), "make_list")) return 1;
    if (!check(d.insert(k("queue"), 0, crdt::value{"first"}), "insert")) return 1;
    if (!check(d.insert(k("queue"), 1, crdt::value{"third"}), "insert")) return 1;
    // Insert in the middle: "third" shifts to index 2.
    if (!check(d.insert(k("queue"), 1, crdt::value{"second"}), "insert")) return 1;
    if (!show(d)) return 1;  // {"queue":["first","second","third"]}

    // Remove the middle element; "third" takes index 1.
    if (!check(d.remove(at("queue", 1)), "remove")) return 1;
    if (!show(d)) return 1;  // {"queue":["first","third"]}

    // A list can hold containers too: a map at index 1.
    if (!check(d.make_map_at(k("queue"), 1), "make_map_at")) return 1;
    if (!check(d.put(at("queue", 1), "done", crdt::value{true}), "put")) return 1;
    if (!show(d)) return 1;  // {"queue":["first",{"done":true},"third"]}
    return 0;
}
