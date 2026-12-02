#pragma once

#define CRDTCXX_VERSION_MAJOR 0
#define CRDTCXX_VERSION_MINOR 13
#define CRDTCXX_VERSION_PATCH 1
#define CRDTCXX_VERSION_STRING "0.13.1"

namespace crdt {

// The library version as a string, e.g. "0.13.1". Never NULL.
inline const char* version_string() noexcept { return CRDTCXX_VERSION_STRING; }

}  // namespace crdt
