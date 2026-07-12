// ============================================================================
// benchmark_main.cpp — throughput and memory benchmarks.
//
// NOTE: this is a SOFTWARE benchmark, not a latency benchmark. Numbers are
// wall-clock (std::chrono::steady_clock) on whatever machine runs it — no
// core pinning, no warm-cache discipline, no kernel bypass. They demonstrate
// the data structure's asymptotics, not HFT-grade latency (see README §10).
//
// Memory is measured as process private bytes (Windows: GetProcessMemoryInfo;
// Linux: /proc/self/status VmRSS), sampled while ONE book grows through
// 10k -> 100k -> 1M resting orders, delta vs. a baseline taken before the
// first insert. Run first, before other benchmarks pollute the heap.
// ============================================================================

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

#include "MatchingEngine.hpp"
#include "OrderBook.hpp"

#if defined(_WIN32)
  #ifndef NOMINMAX
  #define NOMINMAX
  #endif
  #ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
  #endif
  #define PSAPI_VERSION 1
  #include <windows.h>
  #include <psapi.h>
static std::size_t processPrivateBytes() {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(),
                             reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
                             sizeof(pmc))) {
        return static_cast<std::size_t>(pmc.PrivateUsage);
    }
    return 0;
}
#elif defined(__linux__)
  #include <fstream>
static std::size_t processPrivateBytes() {
    std::ifstream status("/proc/self/status");
    std::string line;
    while (std::getline(status, line)) {
        if (line.rfind("VmRSS:", 0) == 0) {
            std::size_t kb = 0;
            if (std::sscanf(line.c_str(), "VmRSS: %zu", &kb) == 1) return kb * 1024;
        }
    }
    return 0;
}
#else
static std::size_t processPrivateBytes() { return 0; }  // reported as n/a
#endif

using namespace lob;
using Clock = std::chrono::steady_clock;

namespace {

double secondsSince(Clock::time_point t0) {
    return std::chrono::duration<double>(Clock::now() - t0).count();
}

std::string commafy(unsigned long long v) {
    std::string s = std::to_string(v);
    for (int pos = static_cast<int>(s.size()) - 3; pos > 0; pos -= 3) {
        s.insert(static_cast<std::size_t>(pos), ",");
    }
    return s;
}

Order makeRestingLimit(uint64_t id, Side side, double price, uint64_t qty) {
    Order o;
    o.orderId  = id;
    o.side     = side;
    o.type     = OrderType::LIMIT;
    o.tif      = TimeInForce::GTC;
    o.price    = price;
    o.quantity = qty;
    return o;
}

// n non-crossing resting orders, spread over 1000 price levels per side.
std::vector<Order> makeOrderSet(std::size_t n) {
    std::vector<Order> orders;
    orders.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        const bool bid   = (i % 2) == 0;
        const int  level = static_cast<int>((i / 2) % 1000);
        const double price = bid ? 99.99 - level * 0.01 : 100.01 + level * 0.01;
        orders.push_back(makeRestingLimit(static_cast<uint64_t>(i + 1),
                                          bid ? Side::BID : Side::ASK, price, 10));
    }
    return orders;
}

struct ThroughputRow {
    const char* name;
    unsigned long long ops;
    double seconds;
    unsigned long long perSecond;
};

}  // namespace

int main() {
    std::printf("=============================================================\n");
    std::printf(" ORDER BOOK SIMULATOR — BENCHMARKS\n");
    std::printf(" (software benchmark: wall-clock std::chrono, single thread,\n");
    std::printf("  Release build; NOT an HFT latency measurement)\n");
    std::printf("=============================================================\n\n");

    // ------------------------------------------------------------------
    // Memory first, before anything else touches the heap: one book grows
    // through the three checkpoints; deltas vs. pre-insert baseline.
    // ------------------------------------------------------------------
    const std::size_t checkpoints[3] = {10'000, 100'000, 1'000'000};
    std::size_t memAt[3] = {0, 0, 0};
    {
        OrderBook memBook;
        const std::size_t baseline = processPrivateBytes();
        std::size_t next = 0;
        for (std::size_t i = 1; i <= 1'000'000; ++i) {
            const bool bid   = (i % 2) == 0;
            const int  level = static_cast<int>((i / 2) % 2000);
            Order o = makeRestingLimit(static_cast<uint64_t>(i),
                                       bid ? Side::BID : Side::ASK,
                                       bid ? 99.99 - level * 0.01
                                           : 100.01 + level * 0.01,
                                       10);
            memBook.addOrder(o);
            if (next < 3 && i == checkpoints[next]) {
                const std::size_t now = processPrivateBytes();
                memAt[next] = (now > baseline) ? now - baseline : 0;
                ++next;
            }
        }
    }

    std::vector<ThroughputRow> rows;

    // ------------------------------------------------------------------
    // 1) insertion throughput: 1,000,000 resting limit orders
    // ------------------------------------------------------------------
    const std::size_t N = 1'000'000;
    std::vector<Order> orders = makeOrderSet(N);  // built outside the timer
    OrderBook book;
    auto t0 = Clock::now();
    for (const Order& o : orders) book.addOrder(o);
    const double insertSec = secondsSince(t0);
    rows.push_back({"limit order insertion", N, insertSec,
                    static_cast<unsigned long long>(N / insertSec)});

    // ------------------------------------------------------------------
    // 2) cancel throughput: all 1,000,000, in random order
    // ------------------------------------------------------------------
    std::vector<uint64_t> ids(N);
    for (std::size_t i = 0; i < N; ++i) ids[i] = static_cast<uint64_t>(i + 1);
    std::mt19937_64 rng(7);
    std::shuffle(ids.begin(), ids.end(), rng);
    t0 = Clock::now();
    for (uint64_t id : ids) book.cancelOrder(id);
    const double cancelSec = secondsSince(t0);
    rows.push_back({"order cancellation (random order)", N, cancelSec,
                    static_cast<unsigned long long>(N / cancelSec)});

    // ------------------------------------------------------------------
    // 3) matching throughput — MARKET orders.
    // Book: 100,000 resting asks (qty 10, 100 levels = 1,000,000 units).
    // Aggressors: 10,000 market buys of 100 => 10 fills each, book exactly
    // exhausted. Reported as trades (fills) per second.
    // ------------------------------------------------------------------
    unsigned long long tradesMarket = 0;
    double marketSec = 0.0;
    {
        MatchingEngine engine;
        for (std::size_t i = 0; i < 100'000; ++i) {
            engine.submitOrder(makeRestingLimit(
                static_cast<uint64_t>(i + 1), Side::ASK,
                100.01 + static_cast<double>(i % 100) * 0.01, 10));
        }
        std::vector<Order> aggressors;
        aggressors.reserve(10'000);
        for (std::size_t i = 0; i < 10'000; ++i) {
            Order o;
            o.orderId  = static_cast<uint64_t>(200'001 + i);
            o.side     = Side::BID;
            o.type     = OrderType::MARKET;
            o.tif      = TimeInForce::IOC;
            o.quantity = 100;
            aggressors.push_back(o);
        }
        t0 = Clock::now();
        for (const Order& o : aggressors) {
            tradesMarket += engine.submitOrder(o).trades.size();
        }
        marketSec = secondsSince(t0);
    }
    rows.push_back({"matching: market orders (fills/s)", tradesMarket, marketSec,
                    static_cast<unsigned long long>(tradesMarket / marketSec)});

    // ------------------------------------------------------------------
    // 4) matching throughput — aggressive (crossing) LIMIT orders.
    // Same prefill; aggressors are limit buys at 101.00 sweeping all levels.
    // ------------------------------------------------------------------
    unsigned long long tradesLimit = 0;
    double limitSec = 0.0;
    {
        MatchingEngine engine;
        for (std::size_t i = 0; i < 100'000; ++i) {
            engine.submitOrder(makeRestingLimit(
                static_cast<uint64_t>(i + 1), Side::ASK,
                100.01 + static_cast<double>(i % 100) * 0.01, 10));
        }
        std::vector<Order> aggressors;
        aggressors.reserve(10'000);
        for (std::size_t i = 0; i < 10'000; ++i) {
            aggressors.push_back(makeRestingLimit(
                static_cast<uint64_t>(200'001 + i), Side::BID, 101.00, 100));
        }
        t0 = Clock::now();
        for (const Order& o : aggressors) {
            tradesLimit += engine.submitOrder(o).trades.size();
        }
        limitSec = secondsSince(t0);
    }
    rows.push_back({"matching: crossing limit orders (fills/s)", tradesLimit,
                    limitSec,
                    static_cast<unsigned long long>(tradesLimit / limitSec)});

    // ------------------------------------------------------------------
    // report
    // ------------------------------------------------------------------
    std::printf(" %-42s %14s %10s %16s\n", "benchmark", "operations", "time (s)",
                "throughput");
    std::printf(" %-42s %14s %10s %16s\n", "------------------------------------------",
                "--------------", "----------", "----------------");
    for (const ThroughputRow& r : rows) {
        std::printf(" %-42s %14s %10.3f %13s /s\n", r.name, commafy(r.ops).c_str(),
                    r.seconds, commafy(r.perSecond).c_str());
    }

    std::printf("\n memory usage (process private bytes above pre-insert baseline)\n");
    std::printf(" %-20s %18s %14s\n", "resting orders", "private bytes", "bytes/order");
    std::printf(" %-20s %18s %14s\n", "--------------------", "------------------",
                "--------------");
    for (int i = 0; i < 3; ++i) {
        if (memAt[i] == 0) {
            std::printf(" %-20s %18s %14s\n",
                        commafy(checkpoints[i]).c_str(), "n/a", "n/a");
        } else {
            std::printf(" %-20s %18s %14llu\n", commafy(checkpoints[i]).c_str(),
                        commafy(memAt[i]).c_str(),
                        static_cast<unsigned long long>(memAt[i] / checkpoints[i]));
        }
    }
    std::printf("\n done.\n");
    return 0;
}
