#pragma once

#define CRDTCXX_VERSION_MAJOR 0
#define CRDTCXX_VERSION_MINOR 11
#define CRDTCXX_VERSION_PATCH 0
#define CRDTCXX_VERSION_STRING "0.11.0"

namespace crdt {

// The library version as a string, e.g. "0.11.0". Never NULL.
inline const char* version_string() noexcept { return CRDTCXX_VERSION_STRING; }

}  // namespace crdt
