// libFuzzer target for the crdtcxx sync-session message path
// (sync_session::deliver). Every input must satisfy the
// invariants in check_session.hxx; a violation aborts, which
// libFuzzer records as a crash.
#include <cstddef>
#include <cstdint>
#include <cstdlib>

#include "check_session.hxx"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size) {
    if (!crdt_check_session(data, size)) std::abort();
    return 0;
}
