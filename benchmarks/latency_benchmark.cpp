// ============================================================================
// latency_benchmark.cpp — per-operation latency percentiles.
//
// MEASUREMENT METHODOLOGY (stated up front; as important as the numbers):
//   * Clock: std::chrono::high_resolution_clock. On MSVC this is an alias of
//     steady_clock backed by QueryPerformanceCounter; the measured tick
//     granularity is printed first — percentiles quantize to multiples of it.
//   * Warm-up: the first 1,000 operations of EVERY scenario run before
//     sampling starts and are discarded (cache/allocator/branch warm-up).
//   * Single-operation timing: each sample is one clock pair around ONE
//     operation. Never batch-amortized — batch timing averages away exactly
//     the tail (p99/p99.9) this benchmark exists to expose.
//   * Sample count: 100,000 timed operations per scenario.
//   * Percentiles: exact, from a fully sorted sample array —
//     p(q) = sorted[ceil(q*N) - 1]. No histogram approximation.
//   * Contended scenarios: 3 background writer threads hammer the SAME lock
//     (insert/cancel cycles in a disjoint price region) while the measured
//     thread samples. Expect fatter tails — that is the honest cost of
//     thread safety, reported rather than hidden.
//   * "match" operation = one market order submission that sweeps 10 resting
//     orders (10 fills), so one sample covers the full multi-fill path.
// ============================================================================

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <deque>
#include <numeric>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "ConcurrentMatchingEngine.hpp"

using namespace lob;
using HRC = std::chrono::high_resolution_clock;

namespace {

volatile uint64_t g_sink = 0;  // defeats dead-code elimination of results

constexpr int kWarmup  = 1000;
constexpr int kSamples = 100000;

uint64_t toNs(HRC::duration d) {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(d).count());
}

uint64_t clockGranularityNs() {
    uint64_t best = UINT64_MAX;
    for (int i = 0; i < 50000; ++i) {
        const auto a = HRC::now();
        auto b = HRC::now();
        while (b == a) b = HRC::now();
        const uint64_t d = toNs(b - a);
        if (d > 0 && d < best) best = d;
    }
    return best;
}

struct Pcts {
    uint64_t p50, p95, p99, p999, mx;
    double mean;
};

Pcts percentiles(std::vector<uint64_t>& v) {
    std::sort(v.begin(), v.end());
    auto at = [&v](double q) {
        std::size_t idx = std::size_t(std::ceil(q * double(v.size())));
        if (idx > 0) --idx;
        if (idx >= v.size()) idx = v.size() - 1;
        return v[idx];
    };
    const double mean =
        double(std::accumulate(v.begin(), v.end(), uint64_t(0))) / double(v.size());
    return Pcts{at(0.50), at(0.95), at(0.99), at(0.999), v.back(), mean};
}

Order makeLimit(uint64_t id, Side side, double price, uint64_t qty) {
    Order o;
    o.orderId  = id;
    o.side     = side;
    o.type     = OrderType::LIMIT;
    o.price    = price;
    o.quantity = qty;
    o.tif      = TimeInForce::GTC;
    return o;
}

Order makeMarketBuy(uint64_t id, uint64_t qty) {
    Order o;
    o.orderId  = id;
    o.side     = Side::BID;
    o.type     = OrderType::MARKET;
    o.price    = 0.0;
    o.quantity = qty;
    o.tif      = TimeInForce::IOC;
    return o;
}

// ---- background contention (3 writers on the same lock, disjoint prices) --
struct Contender {
    std::atomic<bool> stop{false};
    std::vector<std::thread> threads;

    void start(ConcurrentMatchingEngine& eng, int n) {
        for (int w = 0; w < n; ++w) {
            threads.emplace_back([&eng, this, w]() {
                const uint64_t base = 3'500'000'000ULL + 100'000'000ULL * uint64_t(w);
                uint64_t next = 0;
                std::deque<uint64_t> mine;
                std::mt19937_64 rng(uint64_t(w) + 5);
                while (!stop.load(std::memory_order_relaxed)) {
                    if ((rng() & 1) != 0 || mine.size() < 512) {
                        const uint64_t id = base + next++;
                        eng.submitOrder(makeLimit(
                            id, Side::BID, 10.0 + double(rng() % 1000) * 0.01, 10));
                        mine.push_back(id);
                    } else {
                        eng.cancelOrder(mine.front());
                        mine.pop_front();
                    }
                }
            });
        }
    }
    void finish() {
        stop.store(true, std::memory_order_relaxed);
        for (auto& t : threads) t.join();
        threads.clear();
    }
};

// ---- scenario samplers (templated: MatchingEngine or Concurrent...) --------
template <typename Engine>
std::vector<uint64_t> sampleInsert(Engine& eng) {
    std::vector<uint64_t> out;
    out.reserve(kSamples);
    uint64_t sink = 0;
    for (int i = 0; i < kWarmup + kSamples; ++i) {
        const Order o = makeLimit(uint64_t(i) + 1, Side::BID,
                                  90.0 + double(i % 1000) * 0.01, 10);
        const auto t0 = HRC::now();
        const MatchResult r = eng.submitOrder(o);
        const auto t1 = HRC::now();
        sink += r.remainingOrder.quantity;
        if (i >= kWarmup) out.push_back(toNs(t1 - t0));
    }
    g_sink += sink;
    return out;
}

template <typename Engine>
std::vector<uint64_t> sampleCancel(Engine& eng) {
    constexpr uint64_t kCount = kWarmup + kSamples;
    for (uint64_t i = 0; i < kCount; ++i) {
        eng.submitOrder(makeLimit(i + 1, Side::BID,
                                  90.0 + double(i % 1000) * 0.01, 10));
    }
    std::vector<uint64_t> ids(kCount);
    for (uint64_t i = 0; i < kCount; ++i) ids[i] = i + 1;
    std::mt19937_64 rng(11);
    std::shuffle(ids.begin(), ids.end(), rng);

    std::vector<uint64_t> out;
    out.reserve(kSamples);
    uint64_t sink = 0;
    for (uint64_t i = 0; i < kCount; ++i) {
        const auto t0 = HRC::now();
        const bool ok = eng.cancelOrder(ids[i]);
        const auto t1 = HRC::now();
        sink += ok ? 1 : 0;
        if (i >= kWarmup) out.push_back(toNs(t1 - t0));
    }
    g_sink += sink;
    return out;
}

template <typename Engine>
std::vector<uint64_t> sampleMatch(Engine& eng) {
    // Prefill: (warmup+samples)*10 resting asks of qty 10; each timed market
    // buy of qty 100 sweeps exactly 10 of them.
    constexpr uint64_t kOrdersNeeded = uint64_t(kWarmup + kSamples) * 10;
    for (uint64_t i = 0; i < kOrdersNeeded; ++i) {
        eng.submitOrder(makeLimit(i + 1, Side::ASK,
                                  100.01 + double(i % 100) * 0.01, 10));
    }
    std::vector<uint64_t> out;
    out.reserve(kSamples);
    uint64_t sink = 0;
    for (int i = 0; i < kWarmup + kSamples; ++i) {
        const Order o = makeMarketBuy(2'000'000'000ULL + uint64_t(i), 100);
        const auto t0 = HRC::now();
        const MatchResult r = eng.submitOrder(o);
        const auto t1 = HRC::now();
        sink += r.trades.size();
        if (i >= kWarmup) out.push_back(toNs(t1 - t0));
    }
    g_sink += sink;
    return out;
}

void printRow(const char* name, Pcts p) {
    std::printf(" %-34s %8llu %8llu %8llu %9llu %10llu %9.0f\n", name,
                static_cast<unsigned long long>(p.p50),
                static_cast<unsigned long long>(p.p95),
                static_cast<unsigned long long>(p.p99),
                static_cast<unsigned long long>(p.p999),
                static_cast<unsigned long long>(p.mx), p.mean);
}

void printHeader(const char* op) {
    std::printf("\n %s — %d samples/scenario, ns per operation\n", op, kSamples);
    std::printf(" %-34s %8s %8s %8s %9s %10s %9s\n", "scenario", "p50", "p95",
                "p99", "p99.9", "max", "mean");
    std::printf(" %-34s %8s %8s %8s %9s %10s %9s\n",
                "----------------------------------", "--------", "--------",
                "--------", "---------", "----------", "---------");
}

template <typename Sampler>
void runOp(const char* opName, Sampler sampler) {
    printHeader(opName);
    {
        MatchingEngine raw;
        auto s = sampler(raw);
        printRow("single-threaded (no lock)", percentiles(s));
    }
    {
        ConcurrentMatchingEngine eng;
        auto s = sampler(eng);
        printRow("locked, uncontended", percentiles(s));
    }
    {
        ConcurrentMatchingEngine eng;
        Contender contention;
        contention.start(eng, 3);
        auto s = sampler(eng);
        contention.finish();
        printRow("locked, 3 contending writers", percentiles(s));
    }
}

}  // namespace

int main() {
    std::printf("=============================================================\n");
    std::printf(" ORDER BOOK SIMULATOR — LATENCY PERCENTILES\n");
    std::printf(" single-operation timing; %d warm-up ops discarded per\n", kWarmup);
    std::printf(" scenario; exact sorted-array percentiles (no histogram)\n");
    std::printf("=============================================================\n");

    const uint64_t gran = clockGranularityNs();
    std::printf("\n measured clock granularity: %llu ns (percentiles quantize\n",
                static_cast<unsigned long long>(gran));
    std::printf(" to multiples of this; ops faster than one tick read as 0)\n");

    runOp("INSERT (resting limit order)",
          [](auto& eng) { return sampleInsert(eng); });
    runOp("CANCEL (random resting order)",
          [](auto& eng) { return sampleCancel(eng); });
    runOp("MATCH (market order, 10 fills/op)",
          [](auto& eng) { return sampleMatch(eng); });

    std::printf("\n notes:\n");
    std::printf("  * 'locked, uncontended' minus 'single-threaded' = pure shared_mutex\n");
    std::printf("    overhead on this hardware.\n");
    std::printf("  * 'locked, 3 contending writers' shows the tail cost of contention:\n");
    std::printf("    the measured thread queues behind background exclusive holders.\n");
    std::printf("  * software measurement on a general-purpose OS: no core pinning, no\n");
    std::printf("    IRQ isolation — max values include scheduler noise by design.\n");
    std::printf("  (checksum %llu)\n", static_cast<unsigned long long>(g_sink));
    return 0;
}
