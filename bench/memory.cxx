// Memory probe: build a ~100k-op doc, report peak RSS (ru_maxrss)
// and the serialized log size. Not a Google Benchmark: run it once
// and record the numbers in bench/README.md.
//   /tmp/crdt-bench/crdtcxx_memory
#include "crdtcxx/crdtcxx.hxx"

#ifdef _WIN32
#include <windows.h>
#include <psapi.h>  // after windows.h: it needs BOOL/WINAPI/DWORD
#else
#include <sys/resource.h>
#endif

#include <cstdio>
#include <cstdint>
#include <string>
#include <vector>

namespace {

using crdt::path_segment;

crdt::path k(const char* a) { return {path_segment::key_of(a)}; }

long peak_rss_kb() {
#ifdef _WIN32
    // Windows: PeakWorkingSetSize is in bytes.
    PROCESS_MEMORY_COUNTERS counters{};
    if (!GetProcessMemoryInfo(GetCurrentProcess(), &counters,
                              sizeof(counters))) {
        return -1;
    }
    return static_cast<long>(counters.PeakWorkingSetSize / 1024);
#else
    struct rusage usage {};
    if (getrusage(RUSAGE_SELF, &usage) != 0) return -1;
    return static_cast<long>(usage.ru_maxrss);  // Linux: KiB
#endif
}

}  // namespace

int main() {
    crdt::doc d(1);
    (void)d.make_list({}, "items");
    (void)d.put_counter({}, "views");
    const crdt::path items = k("items");
    const crdt::path views = k("views");
    for (std::size_t i = 0; i < 70'000; ++i) {
        if (d.put({}, "key_" + std::to_string(i),
                  crdt::value{static_cast<std::int64_t>(i)})) {
            std::fprintf(stderr, "put failed\n");
            return 1;
        }
    }
    for (std::size_t i = 0; i < 20'000; ++i) {
        if (d.insert(items, i, crdt::value{static_cast<std::int64_t>(i)})) {
            std::fprintf(stderr, "insert failed\n");
            return 1;
        }
    }
    for (std::size_t i = 0; i < 10'000; ++i) {
        if (d.increment(views, 1)) {
            std::fprintf(stderr, "increment failed\n");
            return 1;
        }
    }
    std::printf("ops: %zu\n", d.op_count());
    std::printf("peak RSS after build: %ld KiB\n", peak_rss_kb());
    std::vector<std::uint8_t> bytes;
    if (d.save(bytes)) {
        std::fprintf(stderr, "save failed\n");
        return 1;
    }
    std::printf("log size: %zu bytes (%.1f bytes/op)\n", bytes.size(),
                static_cast<double>(bytes.size()) /
                    static_cast<double>(d.op_count()));
    std::printf("peak RSS after save: %ld KiB\n", peak_rss_kb());
    crdt::doc e(2);
    if (e.load(bytes)) {
        std::fprintf(stderr, "load failed\n");
        return 1;
    }
    std::printf("peak RSS after load into second doc: %ld KiB\n", peak_rss_kb());
    return 0;
}
