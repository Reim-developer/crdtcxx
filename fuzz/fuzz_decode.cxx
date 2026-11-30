// libFuzzer target for the crdtcxx op-log decoder (doc::load).
//
// Every input, valid or malformed, must satisfy the invariants in
// check_input.hxx: no crash, no hang, no leak (ASan owns the last two),
// and the load/save/reload/idempotency round-trip holds. A violation
// aborts, which libFuzzer records as a crash.
#include <cstddef>
#include <cstdint>
#include <cstdlib>

#include "check_input.hxx"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size) {
    if (!crdt_check_input(data, size)) std::abort();
    return 0;
}
