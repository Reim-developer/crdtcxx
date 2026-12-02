// sync_doc: one doc shared by several threads.
//
// Shows the thread-safe wrapper: worker threads increment one
// shared counter through sync_doc, each call locking around
// the single-threaded doc inside, and every increment lands.
// The same calls on a bare crdt::doc would race.
#include <crdtcxx/crdtcxx.hxx>

#include <iostream>
#include <string>
#include <thread>
#include <vector>

int main() {
    crdt::sync_doc shared(1);
    if (shared.put_counter({}, "visits")) return 1;

    constexpr int kThreads = 4;
    constexpr int kEach = 250;
    std::vector<std::thread> workers;
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&] {
            for (int i = 0; i < kEach; ++i)
                crdt::must(shared.increment({"visits"}, 1));
        });
    }
    for (auto& w : workers) w.join();

    std::string out;
    if (shared.dump(out)) return 1;
    std::cout << out << '\n';
    const std::string expected =
        "{\"visits\":counter(" + std::to_string(kThreads * kEach) + ")}";
    return out == expected ? 0 : 1;
}
