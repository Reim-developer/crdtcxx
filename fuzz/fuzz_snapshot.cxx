// libFuzzer target for the crdtcxx snapshot decoder
// (doc::load_snapshot). Every input must satisfy the
// invariants in check_snapshot.hxx; a violation aborts, which
// libFuzzer records as a crash.
#include <cstddef>
#include <cstdint>
#include <cstdlib>

#include "check_snapshot.hxx"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size) {
    if (!crdt_check_snapshot(data, size)) std::abort();
    return 0;
}
