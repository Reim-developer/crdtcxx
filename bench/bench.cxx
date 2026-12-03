// Benchmarks for crdtcxx. All numbers are ops/s (higher is better)
// unless stated otherwise. Run with:
//   cmake -S . -B /tmp/crdt-bench -DCMAKE_BUILD_TYPE=Release
//   cmake --build /tmp/crdt-bench -j4 --target crdtcxx_bench
//   /tmp/crdt-bench/crdtcxx_bench --benchmark_repetitions=5
//       --benchmark_report_aggregates_only=true
//   /tmp/crdt-bench/crdtcxx_memory   # peak RSS for a ~100k-op doc
//
// The baseline numbers live in bench/README.md. Every benchmark builds
// its state with timing paused; the timed loop measures only the op
// under test. Iteration counts are fixed so a slow path cannot make a
// single benchmark run for minutes (notably list inserts, which
// rebuild the visible sequence on every insert in v0.1.0).
//
// TIMING RULE (learned the hard way, 2026-11-29): exactly ONE
// PauseTiming per iteration, at the top, and NO trailing PauseTiming.
// In Google Benchmark 1.8.3, StopTimer() banks a bogus interval from
// a stale start time when called while already paused (its BM_CHECK
// does not abort in a Release build), so a trailing pause followed by
// the next iteration's leading pause counts the timed section TWICE
// and also counts the per-iteration teardown. Proven with a sanity
// benchmark: 10 ms timed + 50 ms paused reported 20 ms with the
// trailing pause, 10 ms without it. Benchmarks that build a fresh doc
// per iteration therefore hand it to `prev` and destroy the previous
// iteration's doc at the top of the next iteration, while paused —
// destroying a 100k-op doc costs ~22 ms and must never be timed.
//
// Item/byte counters are accumulated by hand and set once after the
// loop: state.iterations() is 0 inside the loop in benchmark 1.8.3,
// so SetItemsProcessed(state.iterations() * N) silently records 0.

#include "crdtcxx/crdtcxx.hxx"
#include "internal.hxx"

#include <benchmark/benchmark.h>

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace {

using crdt::path_segment;

crdt::path k(const char* a) { return {path_segment::key_of(a)}; }

// Distinct keys for the map benchmarks, pre-generated outside timing.
std::vector<std::string> make_keys(std::size_t n) {
    std::vector<std::string> keys;
    keys.reserve(n);
    for (std::size_t i = 0; i < n; ++i) keys.push_back("key_" + std::to_string(i));
    return keys;
}

void build_list(crdt::doc& d, std::size_t n) {
    if (d.make_list({}, "items")) return;
    const crdt::path p = k("items");
    for (std::size_t i = 0; i < n; ++i) {
        if (d.insert(p, i, crdt::value{static_cast<std::int64_t>(i)})) return;
    }
}

// A 100k-op mixed log: map puts, list appends, counter increments.
// Built once per process (function-local static): building the list
// part through the public API is quadratic in v0.1.0 (every insert
// rebuilds the visible sequence), so rebuilding it per benchmark
// would dominate the run.
struct big_log {
    std::vector<std::uint8_t> bytes;
    std::size_t op_count = 0;
};

const big_log& make_big_log() {
    static const big_log log = [] {
        crdt::doc d(1);
        (void)d.make_list({}, "items");
        (void)d.put_counter({}, "views");
        const crdt::path items = k("items");
        const crdt::path views = k("views");
        std::size_t n = 0;
        for (std::size_t i = 0; i < 70'000; ++i) {
            (void)d.put({}, "key_" + std::to_string(i),
                        crdt::value{static_cast<std::int64_t>(i)});
            ++n;
        }
        for (std::size_t i = 0; i < 20'000; ++i) {
            (void)d.insert(items, i, crdt::value{static_cast<std::int64_t>(i)});
            ++n;
        }
        for (std::size_t i = 0; i < 10'000; ++i) {
            (void)d.increment(views, 1);
            ++n;
        }
        big_log out;
        out.op_count = n;
        (void)d.save(out.bytes);
        return out;
    }();
    return log;
}

// ---------------------------------------------------------------- map --

void BM_MapPutNew(benchmark::State& state) {
    const std::vector<std::string> keys = make_keys(50'000);
    std::int64_t done = 0;
    std::unique_ptr<crdt::doc> prev;
    for (auto _ : state) {
        state.PauseTiming();
        prev.reset();
        auto d = std::make_unique<crdt::doc>(1);
        state.ResumeTiming();
        for (int i = 0; i < 20'000; ++i) {
            if (d->put({}, keys[static_cast<std::size_t>(i)],
                       crdt::value{static_cast<std::int64_t>(i)})) {
                state.SkipWithError("put failed");
                break;
            }
        }
        prev = std::move(d);
        done += 20'000;
    }
    state.SetItemsProcessed(done);
}
BENCHMARK(BM_MapPutNew)->Iterations(5)->Repetitions(3)->Unit(benchmark::kMicrosecond);

void BM_MapPutSame(benchmark::State& state) {
    std::int64_t done = 0;
    std::unique_ptr<crdt::doc> prev;
    for (auto _ : state) {
        state.PauseTiming();
        prev.reset();
        auto d = std::make_unique<crdt::doc>(1);
        state.ResumeTiming();
        for (int i = 0; i < 20'000; ++i) {
            if (d->put({}, "same", crdt::value{static_cast<std::int64_t>(i)})) {
                state.SkipWithError("put failed");
                break;
            }
        }
        prev = std::move(d);
        done += 20'000;
    }
    state.SetItemsProcessed(done);
}
BENCHMARK(BM_MapPutSame)->Iterations(5)->Repetitions(3)->Unit(benchmark::kMicrosecond);

// ---------------------------------------------------------------- list --

void BM_ListAppend(benchmark::State& state) {
    std::int64_t done = 0;
    std::unique_ptr<crdt::doc> prev;
    for (auto _ : state) {
        state.PauseTiming();
        prev.reset();
        auto d = std::make_unique<crdt::doc>(1);
        build_list(*d, 2'000);
        const crdt::path p = k("items");
        state.ResumeTiming();
        for (int i = 0; i < 500; ++i) {
            if (d->insert(p, 2'000 + static_cast<std::size_t>(i),
                          crdt::value{static_cast<std::int64_t>(i)})) {
                state.SkipWithError("insert failed");
                break;
            }
        }
        prev = std::move(d);
        done += 500;
    }
    state.SetItemsProcessed(done);
}
BENCHMARK(BM_ListAppend)->Iterations(3)->Repetitions(3)->Unit(benchmark::kMicrosecond);

void BM_ListInsertHead(benchmark::State& state) {
    std::int64_t done = 0;
    std::unique_ptr<crdt::doc> prev;
    for (auto _ : state) {
        state.PauseTiming();
        prev.reset();
        auto d = std::make_unique<crdt::doc>(1);
        build_list(*d, 2'000);
        const crdt::path p = k("items");
        state.ResumeTiming();
        for (int i = 0; i < 500; ++i) {
            if (d->insert(p, 0, crdt::value{static_cast<std::int64_t>(i)})) {
                state.SkipWithError("insert failed");
                break;
            }
        }
        prev = std::move(d);
        done += 500;
    }
    state.SetItemsProcessed(done);
}
BENCHMARK(BM_ListInsertHead)->Iterations(3)->Repetitions(3)->Unit(benchmark::kMicrosecond);

void BM_ListInsertMiddle(benchmark::State& state) {
    std::int64_t done = 0;
    std::unique_ptr<crdt::doc> prev;
    for (auto _ : state) {
        state.PauseTiming();
        prev.reset();
        auto d = std::make_unique<crdt::doc>(1);
        build_list(*d, 2'000);
        const crdt::path p = k("items");
        state.ResumeTiming();
        for (int i = 0; i < 500; ++i) {
            const std::size_t mid = 1'000 + static_cast<std::size_t>(i) / 2;
            if (d->insert(p, mid, crdt::value{static_cast<std::int64_t>(i)})) {
                state.SkipWithError("insert failed");
                break;
            }
        }
        prev = std::move(d);
        done += 500;
    }
    state.SetItemsProcessed(done);
}
BENCHMARK(BM_ListInsertMiddle)->Iterations(3)->Repetitions(3)->Unit(benchmark::kMicrosecond);

void BM_ListRemoveHead(benchmark::State& state) {
    std::int64_t done = 0;
    std::unique_ptr<crdt::doc> prev;
    for (auto _ : state) {
        state.PauseTiming();
        prev.reset();
        auto d = std::make_unique<crdt::doc>(1);
        build_list(*d, 2'000);
        const crdt::path p = k("items");
        state.ResumeTiming();
        for (int i = 0; i < 500; ++i) {
            const crdt::path target{p[0], path_segment::index_of(0)};
            if (d->remove(target)) {
                state.SkipWithError("remove failed");
                break;
            }
        }
        prev = std::move(d);
        done += 500;
    }
    state.SetItemsProcessed(done);
}
BENCHMARK(BM_ListRemoveHead)->Iterations(3)->Repetitions(3)->Unit(benchmark::kMicrosecond);

void BM_MoveMiddle(benchmark::State& state) {
    std::int64_t done = 0;
    std::unique_ptr<crdt::doc> prev;
    for (auto _ : state) {
        state.PauseTiming();
        prev.reset();
        auto d = std::make_unique<crdt::doc>(1);
        build_list(*d, 10'000);
        const crdt::path p = k("items");
        state.ResumeTiming();
        // Alternate directions so each move relocates a
        // mid-list element across half the list.
        for (int i = 0; i < 200; ++i) {
            const std::size_t from = i % 2 == 0 ? 2'500 : 7'500;
            const std::size_t to = i % 2 == 0 ? 7'500 : 2'500;
            if (d->move(p, from, to)) {
                state.SkipWithError("move failed");
                break;
            }
        }
        prev = std::move(d);
        done += 200;
    }
    state.SetItemsProcessed(done);
}
BENCHMARK(BM_MoveMiddle)->Iterations(3)->Repetitions(3)->Unit(benchmark::kMicrosecond);

void BM_MoveSyncConcurrent(benchmark::State& state) {
    std::int64_t done = 0;
    std::unique_ptr<crdt::doc> prev_a, prev_b;
    for (auto _ : state) {
        state.PauseTiming();
        prev_a.reset();
        prev_b.reset();
        auto a = std::make_unique<crdt::doc>(1);
        auto b = std::make_unique<crdt::doc>(2);
        build_list(*a, 2'000);
        std::vector<std::uint8_t> bytes;
        (void)a->save(bytes);
        (void)b->load(bytes);
        const crdt::path p = k("items");
        state.ResumeTiming();
        // 100 rounds of concurrent same-region moves merged
        // both ways.
        for (int i = 0; i < 100; ++i) {
            const std::size_t idx = static_cast<std::size_t>(i * 7 % 500);
            if (a->move(p, idx, idx + 500) || b->move(p, idx, idx + 400)) {
                state.SkipWithError("move failed");
                break;
            }
            crdt::state_vector va, vb;
            (void)a->state_vector(va);
            (void)b->state_vector(vb);
            std::vector<std::uint8_t> ab, ba;
            (void)a->save_incremental(vb, ab);
            (void)b->save_incremental(va, ba);
            if (b->load(ab) || a->load(ba)) {
                state.SkipWithError("merge failed");
                break;
            }
        }
        prev_a = std::move(a);
        prev_b = std::move(b);
        done += 200;
    }
    state.SetItemsProcessed(done);
}
BENCHMARK(BM_MoveSyncConcurrent)->Iterations(3)->Repetitions(3)->Unit(benchmark::kMicrosecond);

// ------------------------------------------------------------- counter --

void BM_CounterInc(benchmark::State& state) {
    std::int64_t done = 0;
    std::unique_ptr<crdt::doc> prev;
    for (auto _ : state) {
        state.PauseTiming();
        prev.reset();
        auto d = std::make_unique<crdt::doc>(1);
        (void)d->put_counter({}, "views");
        const crdt::path p = k("views");
        state.ResumeTiming();
        for (int i = 0; i < 20'000; ++i) {
            if (d->increment(p, 1)) {
                state.SkipWithError("increment failed");
                break;
            }
        }
        prev = std::move(d);
        done += 20'000;
    }
    state.SetItemsProcessed(done);
}
BENCHMARK(BM_CounterInc)->Iterations(5)->Repetitions(3)->Unit(benchmark::kMicrosecond);

// -------------------------------------------------------------- codec --

void BM_CodecDecode(benchmark::State& state) {
    const big_log& log = make_big_log();
    std::vector<crdt::detail::op> ops;
    std::int64_t done = 0;
    std::int64_t bytes = 0;
    for (auto _ : state) {
        // Pure decode: bytes -> ops, no apply, no record. (Before this
        // fix the benchmark loaded the log into a fresh doc, which is
        // exactly what LoadFresh measures — the old number was a
        // duplicate of LoadFresh, not a decode measurement.)
        if (crdt::detail::decode_ops(log.bytes.data(), log.bytes.size(), ops))
            state.SkipWithError("decode failed");
        done += static_cast<std::int64_t>(ops.size());
        bytes += static_cast<std::int64_t>(log.bytes.size());
    }
    state.SetItemsProcessed(done);
    state.SetBytesProcessed(bytes);
}
BENCHMARK(BM_CodecDecode)->Iterations(10)->Repetitions(3)->Unit(benchmark::kMicrosecond);

// --------------------------------------------------------- save / load --

void BM_Save(benchmark::State& state) {
    const big_log& log = make_big_log();
    crdt::doc d(1);
    (void)d.load(log.bytes);
    std::vector<std::uint8_t> out;
    std::int64_t done = 0;
    std::int64_t bytes = 0;
    for (auto _ : state) {
        if (d.save(out)) state.SkipWithError("save failed");
        done += static_cast<std::int64_t>(log.op_count);
        bytes += static_cast<std::int64_t>(out.size());
    }
    state.SetItemsProcessed(done);
    state.SetBytesProcessed(bytes);
}
BENCHMARK(BM_Save)->Iterations(10)->Repetitions(3)->Unit(benchmark::kMicrosecond);

void BM_LoadFresh(benchmark::State& state) {
    const big_log& log = make_big_log();
    std::int64_t done = 0;
    std::int64_t bytes = 0;
    std::unique_ptr<crdt::doc> prev;
    for (auto _ : state) {
        state.PauseTiming();
        prev.reset();
        auto d = std::make_unique<crdt::doc>(1);
        state.ResumeTiming();
        if (d->load(log.bytes)) state.SkipWithError("load failed");
        prev = std::move(d);
        done += static_cast<std::int64_t>(log.op_count);
        bytes += static_cast<std::int64_t>(log.bytes.size());
    }
    state.SetItemsProcessed(done);
    state.SetBytesProcessed(bytes);
}
BENCHMARK(BM_LoadFresh)->Iterations(10)->Repetitions(3)->Unit(benchmark::kMicrosecond);

void BM_LoadDuplicate(benchmark::State& state) {
    const big_log& log = make_big_log();
    crdt::doc d(1);
    (void)d.load(log.bytes);
    std::int64_t done = 0;
    for (auto _ : state) {
        if (d.load(log.bytes)) state.SkipWithError("load failed");
        done += static_cast<std::int64_t>(log.op_count);
    }
    state.SetItemsProcessed(done);
}
BENCHMARK(BM_LoadDuplicate)->Iterations(10)->Repetitions(3)->Unit(benchmark::kMicrosecond);

// ------------------------------------------------------ incremental sync --

void BM_IncrementalSave(benchmark::State& state) {
    const big_log& log = make_big_log();
    crdt::doc a(1), b(2);
    (void)a.load(log.bytes);
    (void)b.load(log.bytes);
    // a diverges: 10k more ops b has not seen.
    for (int i = 0; i < 10'000; ++i) {
        (void)a.put({}, "extra_" + std::to_string(i),
                    crdt::value{static_cast<std::int64_t>(i)});
    }
    crdt::state_vector bvec;
    (void)b.state_vector(bvec);
    std::vector<std::uint8_t> out;
    std::int64_t done = 0;
    std::int64_t bytes = 0;
    for (auto _ : state) {
        if (a.save_incremental(bvec, out)) state.SkipWithError("save_incremental failed");
        done += 10'000;
        bytes += static_cast<std::int64_t>(out.size());
    }
    state.SetItemsProcessed(done);
    state.SetBytesProcessed(bytes);
}
BENCHMARK(BM_IncrementalSave)->Iterations(10)->Repetitions(3)->Unit(benchmark::kMicrosecond);

void BM_IncrementalLoad(benchmark::State& state) {
    const big_log& log = make_big_log();
    crdt::doc a(1);
    (void)a.load(log.bytes);
    for (int i = 0; i < 10'000; ++i) {
        (void)a.put({}, "extra_" + std::to_string(i),
                    crdt::value{static_cast<std::int64_t>(i)});
    }
    crdt::state_vector bvec;
    {
        crdt::doc base(2);
        (void)base.load(log.bytes);
        (void)base.state_vector(bvec);
    }
    std::vector<std::uint8_t> delta;  // only the 10k extra ops
    (void)a.save_incremental(bvec, delta);
    std::int64_t done = 0;
    std::unique_ptr<crdt::doc> prev;
    for (auto _ : state) {
        state.PauseTiming();
        prev.reset();
        auto b = std::make_unique<crdt::doc>(2);
        (void)b->load(log.bytes);  // b has the base log already
        state.ResumeTiming();
        if (b->load(delta)) state.SkipWithError("load failed");
        prev = std::move(b);
        done += 10'000;
    }
    state.SetItemsProcessed(done);
}
BENCHMARK(BM_IncrementalLoad)->Iterations(10)->Repetitions(3)->Unit(benchmark::kMicrosecond);

// ------------------------------------------------------ session sync --

// Pump two sessions over a clean pipe until both converge.
bool pump_sessions(crdt::sync_session& a, crdt::sync_session& b) {
    std::vector<std::uint8_t> msg;
    for (int round = 0; round < 100; ++round) {
        while (a.take_outgoing(msg)) {
            if (b.deliver(msg)) return false;
        }
        while (b.take_outgoing(msg)) {
            if (a.deliver(msg)) return false;
        }
        if (a.converged() && b.converged()) return true;
    }
    return false;
}

// state_vector() on a 100k-op doc: the cost should track the
// actor count, not the op count.
void BM_StateVectorLarge(benchmark::State& state) {
    const big_log& log = make_big_log();
    crdt::doc a(1);
    (void)a.load(log.bytes);
    crdt::state_vector vec;
    for (auto _ : state) {
        if (a.state_vector(vec)) state.SkipWithError("state_vector failed");
        benchmark::DoNotOptimize(vec);
    }
}
BENCHMARK(BM_StateVectorLarge)->Iterations(100)->Repetitions(3)->Unit(benchmark::kMicrosecond);

// save_incremental when the peer is only 10 ops behind a
// 100k-op log: the cost should track the delta, not the log.
void BM_IncrementalSaveSmallDelta(benchmark::State& state) {
    const big_log& log = make_big_log();
    crdt::doc a(1), b(2);
    (void)a.load(log.bytes);
    (void)b.load(log.bytes);
    for (int i = 0; i < 10; ++i) {
        (void)a.put({}, "extra_" + std::to_string(i),
                    crdt::value{static_cast<std::int64_t>(i)});
    }
    crdt::state_vector bvec;
    (void)b.state_vector(bvec);
    std::vector<std::uint8_t> out;
    std::int64_t bytes = 0;
    for (auto _ : state) {
        if (a.save_incremental(bvec, out))
            state.SkipWithError("save_incremental failed");
        bytes += static_cast<std::int64_t>(out.size());
    }
    state.SetBytesProcessed(bytes);
}
BENCHMARK(BM_IncrementalSaveSmallDelta)->Iterations(100)->Repetitions(3)->Unit(benchmark::kMicrosecond);

// Full session sync: a 100k-op doc converges an empty peer.
void BM_SessionSyncLarge(benchmark::State& state) {
    const big_log& log = make_big_log();
    std::int64_t done = 0;
    std::unique_ptr<crdt::doc> prev_a, prev_b;
    for (auto _ : state) {
        state.PauseTiming();
        prev_a.reset();
        prev_b.reset();
        auto a = std::make_unique<crdt::doc>(1);
        auto b = std::make_unique<crdt::doc>(2);
        (void)a->load(log.bytes);
        crdt::sync_session sa(*a), sb(*b);
        (void)sa.start();
        (void)sb.start();
        state.ResumeTiming();
        if (!pump_sessions(sa, sb))
            state.SkipWithError("session sync failed");
        prev_a = std::move(a);
        prev_b = std::move(b);
        done += static_cast<std::int64_t>(log.op_count);
    }
    state.SetItemsProcessed(done);
}
BENCHMARK(BM_SessionSyncLarge)->Iterations(5)->Repetitions(3)->Unit(benchmark::kMicrosecond);

// ---------------------------------------------------------------- allocator --

// A monotonic block pool: allocations bump through large
// blocks, deallocation is a no-op, and the whole pool is
// released at once. This is the shape basic_doc<Alloc> is
// built for — a doc's bulk storage is long-lived and freed
// together at destruction.
struct pool_state {
    std::vector<void*> blocks;
    std::byte* cur = nullptr;
    std::size_t used = 0;
    std::size_t cap = 0;

    ~pool_state() {
        for (void* p : blocks) ::operator delete(p);
    }
    void* bump(std::size_t bytes, std::size_t align) {
        const auto base = reinterpret_cast<std::uintptr_t>(cur);
        const auto aligned =
            (base + used + align - 1) & ~(align - 1);
        const std::size_t offset =
            static_cast<std::size_t>(aligned - base);
        if (cur == nullptr || offset + bytes > cap) {
            const std::size_t block = bytes + align > (256u << 10)
                                          ? bytes + align
                                          : (256u << 10);
            cur = static_cast<std::byte*>(::operator new(block));
            blocks.push_back(cur);
            cap = block;
            used = 0;
            return bump(bytes, align);
        }
        used = offset + bytes;
        return reinterpret_cast<void*>(aligned);
    }
};

template <class T>
struct pool_allocator {
    using value_type = T;
    pool_state* st = nullptr;

    pool_allocator() = default;
    explicit pool_allocator(pool_state* s) noexcept : st(s) {}
    template <class U>
    pool_allocator(const pool_allocator<U>& o) noexcept : st(o.st) {}

    T* allocate(std::size_t n) {
        return static_cast<T*>(st->bump(n * sizeof(T), alignof(T)));
    }
    void deallocate(T*, std::size_t) noexcept {}
    bool operator==(const pool_allocator&) const noexcept = default;
};

using pool_doc = crdt::basic_doc<pool_allocator<std::byte>>;

void BM_SavePool(benchmark::State& state) {
    const big_log& log = make_big_log();
    pool_state pool;
    pool_doc d(1, pool_allocator<std::byte>(&pool));
    (void)d.load(log.bytes);
    std::vector<std::uint8_t> out;
    std::int64_t done = 0;
    std::int64_t bytes = 0;
    for (auto _ : state) {
        if (d.save(out)) state.SkipWithError("save failed");
        done += static_cast<std::int64_t>(log.op_count);
        bytes += static_cast<std::int64_t>(out.size());
    }
    state.SetItemsProcessed(done);
    state.SetBytesProcessed(bytes);
}
BENCHMARK(BM_SavePool)->Iterations(10)->Repetitions(3)->Unit(benchmark::kMicrosecond);

void BM_LoadFreshPool(benchmark::State& state) {
    const big_log& log = make_big_log();
    std::int64_t done = 0;
    std::int64_t bytes = 0;
    std::unique_ptr<pool_doc> prev;
    std::unique_ptr<pool_state> prev_pool;
    for (auto _ : state) {
        state.PauseTiming();
        prev.reset();
        prev_pool.reset();
        auto pool = std::make_unique<pool_state>();
        auto d = std::make_unique<pool_doc>(
            1, pool_allocator<std::byte>(pool.get()));
        state.ResumeTiming();
        if (d->load(log.bytes)) state.SkipWithError("load failed");
        prev = std::move(d);
        prev_pool = std::move(pool);
        done += static_cast<std::int64_t>(log.op_count);
        bytes += static_cast<std::int64_t>(log.bytes.size());
    }
    state.SetItemsProcessed(done);
    state.SetBytesProcessed(bytes);
}
BENCHMARK(BM_LoadFreshPool)->Iterations(10)->Repetitions(3)->Unit(benchmark::kMicrosecond);

void BM_SessionSyncLargePool(benchmark::State& state) {
    const big_log& log = make_big_log();
    std::int64_t done = 0;
    std::unique_ptr<pool_doc> prev_a, prev_b;
    std::unique_ptr<pool_state> prev_pa, prev_pb;
    for (auto _ : state) {
        state.PauseTiming();
        prev_a.reset();
        prev_b.reset();
        prev_pa.reset();
        prev_pb.reset();
        auto pa = std::make_unique<pool_state>();
        auto pb = std::make_unique<pool_state>();
        auto a = std::make_unique<pool_doc>(
            1, pool_allocator<std::byte>(pa.get()));
        auto b = std::make_unique<pool_doc>(
            2, pool_allocator<std::byte>(pb.get()));
        (void)a->load(log.bytes);
        crdt::sync_session sa(*a), sb(*b);
        (void)sa.start();
        (void)sb.start();
        state.ResumeTiming();
        if (!pump_sessions(sa, sb))
            state.SkipWithError("session sync failed");
        prev_a = std::move(a);
        prev_b = std::move(b);
        prev_pa = std::move(pa);
        prev_pb = std::move(pb);
        done += static_cast<std::int64_t>(log.op_count);
    }
    state.SetItemsProcessed(done);
}
BENCHMARK(BM_SessionSyncLargePool)->Iterations(5)->Repetitions(3)->Unit(benchmark::kMicrosecond);

void BM_MapPutNewPool(benchmark::State& state) {
    const std::vector<std::string> keys = make_keys(50'000);
    std::int64_t done = 0;
    std::unique_ptr<pool_doc> prev;
    std::unique_ptr<pool_state> prev_pool;
    for (auto _ : state) {
        state.PauseTiming();
        prev.reset();
        prev_pool.reset();
        auto pool = std::make_unique<pool_state>();
        auto d = std::make_unique<pool_doc>(
            1, pool_allocator<std::byte>(pool.get()));
        state.ResumeTiming();
        for (int i = 0; i < 20'000; ++i) {
            if (d->put({}, keys[static_cast<std::size_t>(i)],
                       crdt::value{static_cast<std::int64_t>(i)})) {
                state.SkipWithError("put failed");
                break;
            }
        }
        prev = std::move(d);
        prev_pool = std::move(pool);
        done += 20'000;
    }
    state.SetItemsProcessed(done);
}
BENCHMARK(BM_MapPutNewPool)->Iterations(5)->Repetitions(3)->Unit(benchmark::kMicrosecond);

// ---------------------------------------------------------------- fluent --

// The same 100-op sequence written two ways: sequential doc
// calls, and one editor chain. The editor is a facade over
// the same calls, so the two must cost the same.
void BM_SequentialOps100(benchmark::State& state) {
    std::int64_t done = 0;
    std::unique_ptr<crdt::doc> prev;
    for (auto _ : state) {
        state.PauseTiming();
        prev.reset();
        auto d = std::make_unique<crdt::doc>(1);
        (void)d->make_list({}, "items");
        state.ResumeTiming();
        for (int i = 0; i < 100; ++i) {
            if (d->insert({"items"}, static_cast<std::size_t>(i),
                          crdt::value{static_cast<std::int64_t>(i)}))
                state.SkipWithError("insert failed");
        }
        prev = std::move(d);
        done += 100;
    }
    state.SetItemsProcessed(done);
}
BENCHMARK(BM_SequentialOps100)->Iterations(5)->Repetitions(3)->Unit(benchmark::kMicrosecond);

void BM_FluentChain100(benchmark::State& state) {
    std::int64_t done = 0;
    std::unique_ptr<crdt::doc> prev;
    for (auto _ : state) {
        state.PauseTiming();
        prev.reset();
        auto d = std::make_unique<crdt::doc>(1);
        (void)d->make_list({}, "items");
        state.ResumeTiming();
        auto ed = d->edit();
        for (int i = 0; i < 100; ++i)
            ed.insert({"items"}, static_cast<std::size_t>(i),
                      crdt::value{static_cast<std::int64_t>(i)});
        if (ed.done()) state.SkipWithError("chain failed");
        prev = std::move(d);
        done += 100;
    }
    state.SetItemsProcessed(done);
}
BENCHMARK(BM_FluentChain100)->Iterations(5)->Repetitions(3)->Unit(benchmark::kMicrosecond);

// Session sync with a small delta: both sides hold the 100k-op
// log, one adds 100 ops, sessions converge.
void BM_SessionSyncDelta(benchmark::State& state) {
    const big_log& log = make_big_log();
    std::unique_ptr<crdt::doc> prev_a, prev_b;
    for (auto _ : state) {
        state.PauseTiming();
        prev_a.reset();
        prev_b.reset();
        auto a = std::make_unique<crdt::doc>(1);
        auto b = std::make_unique<crdt::doc>(2);
        (void)a->load(log.bytes);
        (void)b->load(log.bytes);
        for (int i = 0; i < 100; ++i) {
            (void)a->put({}, "extra_" + std::to_string(i),
                         crdt::value{static_cast<std::int64_t>(i)});
        }
        crdt::sync_session sa(*a), sb(*b);
        (void)sa.start();
        (void)sb.start();
        state.ResumeTiming();
        if (!pump_sessions(sa, sb))
            state.SkipWithError("session sync failed");
        prev_a = std::move(a);
        prev_b = std::move(b);
    }
}
BENCHMARK(BM_SessionSyncDelta)->Iterations(10)->Repetitions(3)->Unit(benchmark::kMicrosecond);

// Session sync through the snapshot fallback: the sender has
// compacted its 100k-op log, the peer starts empty.
void BM_SessionSyncSnapshotFallback(benchmark::State& state) {
    const big_log& log = make_big_log();
    std::unique_ptr<crdt::doc> prev_a, prev_b;
    for (auto _ : state) {
        state.PauseTiming();
        prev_a.reset();
        prev_b.reset();
        auto a = std::make_unique<crdt::doc>(1);
        auto b = std::make_unique<crdt::doc>(2);
        (void)a->load(log.bytes);
        crdt::state_vector frontier;
        (void)a->state_vector(frontier);
        (void)a->compact(frontier);
        crdt::sync_session sa(*a), sb(*b);
        (void)sa.start();
        (void)sb.start();
        state.ResumeTiming();
        if (!pump_sessions(sa, sb))
            state.SkipWithError("session sync failed");
        prev_a = std::move(a);
        prev_b = std::move(b);
    }
}
BENCHMARK(BM_SessionSyncSnapshotFallback)->Iterations(5)->Repetitions(3)->Unit(benchmark::kMicrosecond);

// ---------------------------------------------------------------- dump --

void BM_Dump(benchmark::State& state) {
    crdt::doc d(1);
    build_list(d, 2'000);
    std::string out;
    std::int64_t bytes = 0;
    for (auto _ : state) {
        if (d.dump(out)) state.SkipWithError("dump failed");
        bytes += static_cast<std::int64_t>(out.size());
    }
    state.SetBytesProcessed(bytes);
}
BENCHMARK(BM_Dump)->Iterations(20)->Repetitions(3)->Unit(benchmark::kMicrosecond);

}  // namespace

// ---------------------------------------------------------------- text --

// A ~100k-op churn log: the log dwarfs the state. 50,000 puts
// overwrite the same 100 keys, 20,000 list appends are followed by
// 19,000 head removes (1,000 elements survive), and 10,000 counter
// increments collapse into one slot. The final state is ~100 keys +
// 1,000 list elements + 1 counter, so the snapshot is far smaller
// than the full save — the point of the snapshot benches below.
struct churn_log {
    std::vector<std::uint8_t> bytes;
    std::size_t op_count = 0;
    crdt::state_vector frontier;
};

const churn_log& make_churn_log() {
    static const churn_log log = [] {
        crdt::doc d(1);
        for (int i = 0; i < 50'000; ++i) {
            (void)d.put({}, "key_" + std::to_string(i % 100),
                        crdt::value{static_cast<std::int64_t>(i)});
        }
        (void)d.make_list({}, "items");
        const crdt::path items = k("items");
        for (int i = 0; i < 20'000; ++i) {
            (void)d.insert(items, static_cast<std::size_t>(i),
                           crdt::value{static_cast<std::int64_t>(i)});
        }
        for (int i = 0; i < 19'000; ++i) {
            (void)d.remove({items[0], path_segment::index_of(0)});
        }
        (void)d.put_counter({}, "views");
        for (int i = 0; i < 10'000; ++i) (void)d.increment(k("views"), 1);
        churn_log out;
        out.op_count = d.op_count();
        (void)d.save(out.bytes);
        (void)d.state_vector(out.frontier);
        return out;
    }();
    return log;
}

// The churn doc's save after a full-frontier compact (the log is
// empty; only the frontier survives), and its snapshot bytes.
const std::vector<std::uint8_t>& make_compacted_bytes() {
    static const std::vector<std::uint8_t> bytes = [] {
        const churn_log& log = make_churn_log();
        crdt::doc d(1);
        (void)d.load(log.bytes);
        (void)d.compact(log.frontier);
        std::vector<std::uint8_t> out;
        (void)d.save(out);
        return out;
    }();
    return bytes;
}

const std::vector<std::uint8_t>& make_snapshot_bytes() {
    static const std::vector<std::uint8_t> bytes = [] {
        const churn_log& log = make_churn_log();
        crdt::doc d(1);
        (void)d.load(log.bytes);
        std::vector<std::uint8_t> out;
        (void)d.snapshot(out);
        return out;
    }();
    return bytes;
}

// ------------------------------------------------- snapshots / compaction --

// snapshot() is const, so one doc serves every iteration.
void BM_Snapshot(benchmark::State& state) {
    const churn_log& log = make_churn_log();
    crdt::doc d(1);
    (void)d.load(log.bytes);
    std::vector<std::uint8_t> out;
    std::int64_t bytes = 0;
    for (auto _ : state) {
        if (d.snapshot(out)) state.SkipWithError("snapshot failed");
        bytes += static_cast<std::int64_t>(out.size());
    }
    state.SetBytesProcessed(bytes);
}
BENCHMARK(BM_Snapshot)->Iterations(10)->Repetitions(3)->Unit(benchmark::kMicrosecond);

// Compact mutates the doc, so each iteration loads a fresh copy
// (paused) and times only the prune.
void BM_Compact(benchmark::State& state) {
    const churn_log& log = make_churn_log();
    std::unique_ptr<crdt::doc> prev;
    for (auto _ : state) {
        state.PauseTiming();
        prev.reset();
        auto d = std::make_unique<crdt::doc>(1);
        (void)d->load(log.bytes);
        state.ResumeTiming();
        if (d->compact(log.frontier)) state.SkipWithError("compact failed");
        prev = std::move(d);
    }
}
BENCHMARK(BM_Compact)->Iterations(10)->Repetitions(3)->Unit(benchmark::kMicrosecond);

// Save after a full-frontier compact: the pruned log only.
void BM_SaveCompacted(benchmark::State& state) {
    const churn_log& log = make_churn_log();
    crdt::doc d(1);
    (void)d.load(log.bytes);
    (void)d.compact(log.frontier);
    std::vector<std::uint8_t> out;
    std::int64_t bytes = 0;
    for (auto _ : state) {
        if (d.save(out)) state.SkipWithError("save failed");
        bytes += static_cast<std::int64_t>(out.size());
    }
    state.SetBytesProcessed(bytes);
}
BENCHMARK(BM_SaveCompacted)->Iterations(10)->Repetitions(3)->Unit(benchmark::kMicrosecond);

// Load the compacted save (compare with BM_LoadFresh).
void BM_LoadCompacted(benchmark::State& state) {
    const std::vector<std::uint8_t>& bytes = make_compacted_bytes();
    std::unique_ptr<crdt::doc> prev;
    for (auto _ : state) {
        state.PauseTiming();
        prev.reset();
        auto d = std::make_unique<crdt::doc>(1);
        state.ResumeTiming();
        if (d->load(bytes)) state.SkipWithError("load failed");
        prev = std::move(d);
    }
}
BENCHMARK(BM_LoadCompacted)->Iterations(10)->Repetitions(3)->Unit(benchmark::kMicrosecond);

// Load a snapshot into a fresh doc (compare with BM_LoadFresh).
void BM_SnapshotLoad(benchmark::State& state) {
    const std::vector<std::uint8_t>& bytes = make_snapshot_bytes();
    std::unique_ptr<crdt::doc> prev;
    for (auto _ : state) {
        state.PauseTiming();
        prev.reset();
        auto d = std::make_unique<crdt::doc>(1);
        state.ResumeTiming();
        if (d->load_snapshot(bytes)) state.SkipWithError("load_snapshot failed");
        prev = std::move(d);
    }
}
BENCHMARK(BM_SnapshotLoad)->Iterations(10)->Repetitions(3)->Unit(benchmark::kMicrosecond);

// ---------------------------------------------------------------- text --

// Text: inserting a run as ONE op. 100 inserts of a 100-char run at
// the tail — 10,000 characters, 100 ops. Compare with
// BM_ListInsertCharPerChar, which builds the same 10,000 characters
// with 10,000 per-char list inserts.
void BM_TextInsertRun(benchmark::State& state) {
    const std::string run(100, 'x');
    std::int64_t done = 0;
    std::int64_t chars = 0;
    std::unique_ptr<crdt::doc> prev;
    for (auto _ : state) {
        state.PauseTiming();
        prev.reset();
        auto d = std::make_unique<crdt::doc>(1);
        (void)d->make_text({}, "body");
        const crdt::path p = k("body");
        state.ResumeTiming();
        for (int i = 0; i < 100; ++i) {
            if (d->insert_text(p, static_cast<std::size_t>(i) * 100, run)) {
                state.SkipWithError("insert_text failed");
                break;
            }
        }
        prev = std::move(d);
        done += 100;
        chars += 10'000;
    }
    state.SetItemsProcessed(done);
    state.SetBytesProcessed(chars);
}
BENCHMARK(BM_TextInsertRun)->Iterations(5)->Repetitions(3)->Unit(benchmark::kMicrosecond);

// The old way to build text: one list insert per character. Same
// 10,000 characters as BM_TextInsertRun, but 10,000 ops instead of
// 100 — the headline comparison for the text type.
void BM_ListInsertCharPerChar(benchmark::State& state) {
    std::int64_t done = 0;
    std::unique_ptr<crdt::doc> prev;
    for (auto _ : state) {
        state.PauseTiming();
        prev.reset();
        auto d = std::make_unique<crdt::doc>(1);
        (void)d->make_list({}, "chars");
        const crdt::path p = k("chars");
        state.ResumeTiming();
        for (int i = 0; i < 10'000; ++i) {
            if (d->insert(p, static_cast<std::size_t>(i),
                          crdt::value{"x"})) {
                state.SkipWithError("insert failed");
                break;
            }
        }
        prev = std::move(d);
        done += 10'000;
    }
    state.SetItemsProcessed(done);
}
BENCHMARK(BM_ListInsertCharPerChar)->Iterations(3)->Repetitions(3)->Unit(benchmark::kMicrosecond);

// One 10,000-char paste as a single op.
void BM_TextInsertLongPaste(benchmark::State& state) {
    const std::string paste(10'000, 'y');
    std::int64_t done = 0;
    std::int64_t chars = 0;
    std::unique_ptr<crdt::doc> prev;
    for (auto _ : state) {
        state.PauseTiming();
        prev.reset();
        auto d = std::make_unique<crdt::doc>(1);
        (void)d->make_text({}, "body");
        const crdt::path p = k("body");
        state.ResumeTiming();
        if (d->insert_text(p, 0, paste)) {
            state.SkipWithError("insert_text failed");
        }
        prev = std::move(d);
        done += 1;
        chars += 10'000;
    }
    state.SetItemsProcessed(done);
    state.SetBytesProcessed(chars);
}
BENCHMARK(BM_TextInsertLongPaste)->Iterations(5)->Repetitions(3)->Unit(benchmark::kMicrosecond);

// Deleting 100-char ranges from the head of a 10,000-char text.
void BM_TextDelete(benchmark::State& state) {
    const std::string run(10'000, 'z');
    std::int64_t done = 0;
    std::unique_ptr<crdt::doc> prev;
    for (auto _ : state) {
        state.PauseTiming();
        prev.reset();
        auto d = std::make_unique<crdt::doc>(1);
        (void)d->make_text({}, "body");
        const crdt::path p = k("body");
        (void)d->insert_text(p, 0, run);
        state.ResumeTiming();
        for (int i = 0; i < 100; ++i) {
            if (d->delete_text(p, 0, 100)) {
                state.SkipWithError("delete_text failed");
                break;
            }
        }
        prev = std::move(d);
        done += 100;
    }
    state.SetItemsProcessed(done);
}
BENCHMARK(BM_TextDelete)->Iterations(5)->Repetitions(3)->Unit(benchmark::kMicrosecond);

// One 100-op transaction vs 100 single ops: the same 100 puts, so
// the comparison is the price of atomicity (staging scratch doc +
// commit re-validation + group tagging) against 100 separate ops.
void BM_SingleOps100(benchmark::State& state) {
    const std::vector<std::string> keys = make_keys(100);
    std::int64_t done = 0;
    std::unique_ptr<crdt::doc> prev;
    for (auto _ : state) {
        state.PauseTiming();
        prev.reset();
        auto d = std::make_unique<crdt::doc>(1);
        state.ResumeTiming();
        for (int i = 0; i < 100; ++i) {
            if (d->put({}, keys[static_cast<std::size_t>(i)],
                       crdt::value{static_cast<std::int64_t>(i)})) {
                state.SkipWithError("put failed");
                break;
            }
        }
        prev = std::move(d);
        done += 100;
    }
    state.SetItemsProcessed(done);
}
BENCHMARK(BM_SingleOps100)->Iterations(5)->Repetitions(3)->Unit(benchmark::kMicrosecond);

void BM_Transaction100(benchmark::State& state) {
    const std::vector<std::string> keys = make_keys(100);
    std::int64_t done = 0;
    std::unique_ptr<crdt::doc> prev;
    for (auto _ : state) {
        state.PauseTiming();
        prev.reset();
        auto d = std::make_unique<crdt::doc>(1);
        state.ResumeTiming();
        auto tx = d->begin_transaction();
        for (int i = 0; i < 100; ++i) {
            if (tx.put({}, keys[static_cast<std::size_t>(i)],
                       crdt::value{static_cast<std::int64_t>(i)})) {
                state.SkipWithError("stage failed");
                break;
            }
        }
        if (tx.commit()) {
            state.SkipWithError("commit failed");
        }
        prev = std::move(d);
        done += 100;
    }
    state.SetItemsProcessed(done);
}
BENCHMARK(BM_Transaction100)->Iterations(5)->Repetitions(3)->Unit(benchmark::kMicrosecond);

// ---------------------------------------------------------------- path --

// A six-deep map chain, for path-resolution costs. Built once.
struct deep_tree {
    crdt::doc d{1};
    crdt::path leaf;
    deep_tree() {
        const char* names[] = {"alpha", "beta", "gamma",
                               "delta", "epsilon", "zeta"};
        crdt::path cur;
        for (const char* n : names) {
            (void)d.make_map(cur, n);
            cur.push_back(path_segment::key_of(n));
        }
        (void)d.put(cur, "value", crdt::value{std::int64_t{42}});
        cur.push_back(path_segment::key_of("value"));
        leaf = cur;
    }
};

const deep_tree& make_deep_tree() {
    static const deep_tree tree;
    return tree;
}

// get() at depth 7 through a prebuilt path: resolution only.
void BM_PathGetDeep(benchmark::State& state) {
    const deep_tree& tree = make_deep_tree();
    std::int64_t done = 0;
    for (auto _ : state) {
        crdt::value out;
        if (tree.d.get(tree.leaf, out)) {
            state.SkipWithError("get failed");
            break;
        }
        benchmark::DoNotOptimize(out);
        ++done;
    }
    state.SetItemsProcessed(done);
}
BENCHMARK(BM_PathGetDeep)->Iterations(200'000)->Repetitions(3)->Unit(benchmark::kNanosecond);

// get() at depth 7 with the path rebuilt from literals every
// call, the way call sites usually write it: path construction
// plus resolution.
void BM_PathGetDeepLiteral(benchmark::State& state) {
    const deep_tree& tree = make_deep_tree();
    std::int64_t done = 0;
    for (auto _ : state) {
        crdt::value out;
        if (tree.d.get({"alpha", "beta", "gamma", "delta", "epsilon",
                        "zeta", "value"},
                       out)) {
            state.SkipWithError("get failed");
            break;
        }
        benchmark::DoNotOptimize(out);
        ++done;
    }
    state.SetItemsProcessed(done);
}
BENCHMARK(BM_PathGetDeepLiteral)->Iterations(200'000)->Repetitions(3)->Unit(benchmark::kNanosecond);

// Path construction alone: a 7-segment literal path, built
// and destroyed per iteration.
void BM_PathConstructLiteral(benchmark::State& state) {
    std::int64_t done = 0;
    for (auto _ : state) {
        crdt::path p{"alpha", "beta", "gamma", "delta", "epsilon",
                     "zeta", "value"};
        benchmark::DoNotOptimize(p);
        ++done;
    }
    state.SetItemsProcessed(done);
}
BENCHMARK(BM_PathConstructLiteral)->Iterations(200'000)->Repetitions(3)->Unit(benchmark::kNanosecond);

// Path construction alone: a 2-segment literal path (the
// common call-site shape).
void BM_PathConstructShort(benchmark::State& state) {
    std::int64_t done = 0;
    for (auto _ : state) {
        crdt::path p{"users", "name"};
        benchmark::DoNotOptimize(p);
        ++done;
    }
    state.SetItemsProcessed(done);
}
BENCHMARK(BM_PathConstructShort)->Iterations(200'000)->Repetitions(3)->Unit(benchmark::kNanosecond);

// put() to an existing key at depth 6 (parent path rebuilt from
// literals every call).
void BM_PathPutDeep(benchmark::State& state) {
    deep_tree tree;
    std::int64_t done = 0;
    for (auto _ : state) {
        if (tree.d.put({"alpha", "beta", "gamma", "delta", "epsilon",
                        "zeta"},
                       "value",
                       crdt::value{static_cast<std::int64_t>(done)})) {
            state.SkipWithError("put failed");
            break;
        }
        ++done;
    }
    state.SetItemsProcessed(done);
}
BENCHMARK(BM_PathPutDeep)->Iterations(50'000)->Repetitions(3)->Unit(benchmark::kNanosecond);

BENCHMARK_MAIN();
