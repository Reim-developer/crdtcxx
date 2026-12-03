// Fluent editing: chains that stop at the first error.
//
// Shows the three chainable surfaces: doc::edit() (an editor
// whose done() returns the first error), transaction staging
// (chained into commit(), poisoned by a staging failure),
// and checked_doc (chains that throw at the failing call).
// In every case a chain never applies past a failure.
#include <crdtcxx/crdtcxx.hxx>

#include <cstdint>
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
