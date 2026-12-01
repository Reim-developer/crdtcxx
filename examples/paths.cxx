// Paths: addressing nodes in the visible tree. A path is a list of
// segments — strings are map keys, integers are list indices — so
// {"users", 0, "name"} reads as "the name of the first user". The
// empty path {} is the root map. The explicit factories
// path_segment::key_of / index_of build the same segments when a
// call site prefers to say so.
#include <crdtcxx/crdtcxx.hxx>

#include <cstdio>
#include <string>

namespace {

bool check(const std::error_code& ec, const char* what) {
    if (ec) {
        std::fprintf(stderr, "paths: %s failed: %s\n", what,
                     ec.message().c_str());
        return false;
    }
    return true;
}

}  // namespace

int main() {
    crdt::doc d;
    if (!check(d.make_list({}, "users"), "make_list")) return 1;
    if (!check(d.make_map_at({"users"}, 0), "make_map_at")) return 1;
    if (!check(d.put({"users", 0}, "name", "Reim"), "put")) return 1;
    if (!check(d.put({"users", 0}, "role", "developer"), "put"))
        return 1;

    crdt::value out;
    if (!check(d.get({"users", 0, "name"}, out), "get")) return 1;
    std::printf("users[0].name = %s\n",
                std::get<std::string>(out.data).c_str());

    std::string text;
    if (!check(d.dump(text), "dump")) return 1;
    std::printf("%s\n", text.c_str());
    return 0;
}
