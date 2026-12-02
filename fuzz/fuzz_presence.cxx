// libFuzzer target for the crdtcxx presence message path
// (presence::deliver). Every input must satisfy the
// invariants in check_presence.hxx; a violation aborts,
// which libFuzzer records as a crash.
#include <cstddef>
#include <cstdint>
#include <cstdlib>

#include "check_presence.hxx"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size) {
    if (!crdt_check_presence(data, size)) std::abort();
    return 0;
}
