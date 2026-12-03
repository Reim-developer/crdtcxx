#pragma once

#define CRDTCXX_VERSION_MAJOR 0
#define CRDTCXX_VERSION_MINOR 14
#define CRDTCXX_VERSION_PATCH 1
#define CRDTCXX_VERSION_STRING "0.14.0"

namespace crdt {

// The library version as a string, e.g. "0.14.0". Never NULL.
inline const char* version_string() noexcept { return CRDTCXX_VERSION_STRING; }

}  // namespace crdt
