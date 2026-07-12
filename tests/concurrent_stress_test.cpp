// ============================================================================
// concurrent_stress_test.cpp — the concurrency correctness gate.
//
// The five tests here (C1–C5) were pre-declared in PROGRESS_REPORT.md §S0.3
// before this file was written. PASS/FAIL per test; exits non-zero if any
// gate test fails.
//
// PROOF-STRENGTH NOTE: these tests demonstrate the absence of *observed*
// failures under real contention. ThreadSanitizer would additionally prove
// the absence of *data races* on all executed paths (it flags racy accesses
// even when the race causes no visible failure this run) — TSan requires
// clang/gcc and is NOT supported by MSVC, the toolchain here. Documented in
// PROGRESS_REPORT.md rather than glossed over.
// ============================================================================

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <deque>
#include <future>
#include <random>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "ConcurrentMatchingEngine.hpp"

using namespace lob;
using Clock = std::chrono::steady_clock;

namespace {

int g_checkFailures = 0;
int g_testsFailed   = 0;
int g_testsRun      = 0;

#define CHECK(cond, msg)                                                       \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::printf("       CHECK FAILED (line %d): %s\n", __LINE__, msg); \
            ++g_checkFailures;                                                 \
        }                                                                      \
    } while (0)

Order makeLimit(uint64_t id, uint64_t participant, Side side, double price,
                uint64_t qty, TimeInForce tif = TimeInForce::GTC) {
    Order o;
    o.orderId       = id;
    o.participantId = participant;
    o.side          = side;
    o.type          = OrderType::LIMIT;
    o.price         = price;
    o.quantity      = qty;
    o.tif           = tif;
    return o;
}

Order makeMarket(uint64_t id, uint64_t participant, Side side, uint64_t qty) {
    Order o;
    o.orderId       = id;
    o.participantId = participant;
    o.side          = side;
    o.type          = OrderType::MARKET;
    o.price         = 0.0;
    o.quantity      = qty;
    o.tif           = TimeInForce::IOC;
    return o;
}

void runTest(const char* name, void (*fn)()) {
    g_checkFailures = 0;
    fn();
    ++g_testsRun;
    if (g_checkFailures == 0) {
        std::printf("[PASS] %s\n", name);
    } else {
        std::printf("[FAIL] %s  (%d failed check%s)\n", name, g_checkFailures,
                    g_checkFailures == 1 ? "" : "s");
        ++g_testsFailed;
    }
}

// ---------------------------------------------------------------------------
// C1. MULTI-THREADED INSERTION — 8 threads x 10,000 orders at overlapping
//     price levels (all same side, so nothing matches and the count is
//     exact). Plus a deliberate collision: all 8 threads race to submit the
//     SAME order id — exactly one may win, or the seenIds_/index update has
//     a lost-update race.
// ---------------------------------------------------------------------------
void test1_concurrentInsertion() {
    static constexpr int      kThreads     = 8;
    static constexpr uint64_t kPerThread   = 10000;
    static constexpr uint64_t kContestedId = 900001;

    ConcurrentMatchingEngine engine;
    std::atomic<int> rejects{0};
    std::atomic<int> contestedWins{0};

    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&engine, &rejects, &contestedWins, t]() {
            for (uint64_t i = 0; i < kPerThread; ++i) {
                const uint64_t id = uint64_t(t) * kPerThread + i + 1;
                // 100 price levels shared by all threads (overlap on purpose)
                const double price =
                    90.0 + double((i + uint64_t(t) * 13) % 100) * 0.10;
                const MatchResult r = engine.submitOrder(
                    makeLimit(id, uint64_t(t) + 1, Side::BID, price, 10));
                if (r.wasRejected) rejects.fetch_add(1, std::memory_order_relaxed);
            }
            const MatchResult dup = engine.submitOrder(
                makeLimit(kContestedId, uint64_t(t) + 1, Side::BID, 95.0, 10));
            if (!dup.wasRejected) contestedWins.fetch_add(1, std::memory_order_relaxed);
        });
    }
    for (auto& th : threads) th.join();

    CHECK(rejects.load() == 0, "no disjoint-id order may be rejected");
    CHECK(contestedWins.load() == 1,
          "exactly ONE thread may win the contested duplicate id");
    CHECK(engine.openOrderCount() == kThreads * kPerThread + 1,
          "resting count must be exactly 80,001 (none lost, none duplicated)");

    // All threads joined: single-threaded inspection is safe.
    const MatchingEngine& raw = engine.engineUnsynchronized();
    bool allPresent = true;
    for (uint64_t id = 1; id <= uint64_t(kThreads) * kPerThread; ++id) {
        if (!raw.book().containsOrder(id)) { allPresent = false; break; }
    }
    CHECK(allPresent, "every one of the 80,000 ids must be resting (no lost orders)");
    CHECK(raw.book().containsOrder(kContestedId), "the contested id must rest exactly once");

    std::string why;
    CHECK(raw.book().validateIntegrity(&why),
          ("integrity after concurrent inserts: " + why).c_str());
    std::printf("       (C1: %llu resting orders, contested-id winners: %d)\n",
                static_cast<unsigned long long>(engine.openOrderCount()),
                contestedWins.load());
}

// ---------------------------------------------------------------------------
// C2. CANCEL-WHILE-MATCH — one thread sweeps the book with market orders
//     while another hammers cancels on the same resting ids. Detects
//     double-fills, fill/cancel state confusion, use-after-free.
// ---------------------------------------------------------------------------
void test2_cancelWhileMatch() {
    static constexpr uint64_t kResting      = 60000;
    static constexpr uint64_t kQty          = 20;
    static constexpr int      kOpsPerThread = 50000;  // 100,000 ops total

    ConcurrentMatchingEngine engine;
    for (uint64_t i = 0; i < kResting; ++i) {
        engine.submitOrder(makeLimit(i + 1, 1, Side::ASK,
                                     100.00 + double(i % 100) * 0.01, kQty));
    }
    CHECK(engine.openOrderCount() == kResting, "prefill must rest in full");

    std::atomic<bool> go{false};
    std::vector<uint64_t> cancelledOk;  // written by the canceller thread only
    cancelledOk.reserve(kOpsPerThread);

    std::thread matcher([&engine, &go]() {
        while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
        for (int i = 0; i < kOpsPerThread; ++i) {
            engine.submitOrder(
                makeMarket(200001 + uint64_t(i), 2, Side::BID, kQty));
        }
    });
    std::thread canceller([&engine, &go, &cancelledOk]() {
        while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
        std::mt19937_64 rng(97);
        for (int i = 0; i < kOpsPerThread; ++i) {
            const uint64_t id = 1 + rng() % kResting;
            if (engine.cancelOrder(id)) cancelledOk.push_back(id);
        }
    });
    go.store(true, std::memory_order_release);
    matcher.join();
    canceller.join();

    const MatchingEngine& raw = engine.engineUnsynchronized();

    // Per-id traded quantity from the tape (resting side = ASK = sellOrderId).
    std::unordered_map<uint64_t, uint64_t> traded;
    for (const Trade& t : raw.tradeLog()) traded[t.sellOrderId] += t.quantity;
    const std::unordered_set<uint64_t> cancelled(cancelledOk.begin(), cancelledOk.end());

    bool overfill = false;          // an id traded more than it ever had
    bool filledAndCancelled = false;  // mutually exclusive final states violated
    for (const auto& kv : traded) {
        if (kv.second > kQty) { overfill = true; break; }
    }
    for (uint64_t id : cancelled) {
        auto it = traded.find(id);
        // successful cancel removed a POSITIVE remainder => traded < kQty
        if (it != traded.end() && it->second >= kQty) { filledAndCancelled = true; break; }
    }
    bool cancelledStillResting = false;
    for (uint64_t id : cancelled) {
        if (raw.book().containsOrder(id)) { cancelledStillResting = true; break; }
    }

    CHECK(!overfill, "DOUBLE-FILL detected: an order traded more quantity than it had");
    CHECK(!filledAndCancelled,
          "an order was both fully FILLED and successfully CANCELLED (must be exclusive)");
    CHECK(!cancelledStillResting, "a successfully cancelled order is still resting");
    CHECK(!raw.tradeLog().empty(), "the matcher must have generated trades");

    std::string why;
    CHECK(raw.book().validateIntegrity(&why),
          ("integrity after cancel-vs-match: " + why).c_str());
    std::printf("       (C2: %llu trades, %llu cancels succeeded, %llu still resting)\n",
                static_cast<unsigned long long>(raw.tradeLog().size()),
                static_cast<unsigned long long>(cancelledOk.size()),
                static_cast<unsigned long long>(engine.openOrderCount()));
}

// ---------------------------------------------------------------------------
// C3. READER-WRITER RACE — 8 readers snapshot continuously while 4 writers
//     insert/cancel/match for 5 seconds. A torn read would surface as an
//     impossible snapshot: crossed book, non-monotone ladder, zero-quantity
//     level, non-finite price.
// ---------------------------------------------------------------------------
void test3_readerWriterRace() {
    constexpr int kWriters = 4;
    constexpr int kReaders = 8;

    ConcurrentMatchingEngine engine;
    uint64_t seedId = 1;
    for (int i = 0; i < 1000; ++i) {  // two-sided seed book
        engine.submitOrder(makeLimit(seedId++, 1, Side::BID,
                                     99.90 - double(i % 50) * 0.01, 50));
        engine.submitOrder(makeLimit(seedId++, 1, Side::ASK,
                                     100.10 + double(i % 50) * 0.01, 50));
    }

    std::atomic<bool>     stop{false};
    std::atomic<uint64_t> snapshots{0};
    std::atomic<uint64_t> violations{0};
    std::atomic<uint64_t> writeOps{0};

    auto writerFn = [&engine, &stop, &writeOps](int w) {
        std::mt19937_64 rng(1000 + w);
        const uint64_t idBase = 10'000'000ULL * uint64_t(w + 1);
        uint64_t next = 0;
        std::deque<uint64_t> mine;
        while (!stop.load(std::memory_order_relaxed)) {
            const uint32_t roll = uint32_t(rng() % 100);
            if (roll < 2) {  // rare small market order (keeps trade path hot)
                engine.submitOrder(makeMarket(idBase + next++, uint64_t(w) + 2,
                                              (rng() & 1) ? Side::BID : Side::ASK, 10));
            } else if ((roll < 51 || mine.size() < 500) && mine.size() < 25000) {
                const bool bid = (rng() & 1) != 0;
                const double px = bid ? 99.90 - double(rng() % 100) * 0.01
                                      : 100.10 + double(rng() % 100) * 0.01;
                const uint64_t id = idBase + next++;
                engine.submitOrder(makeLimit(id, uint64_t(w) + 2,
                                             bid ? Side::BID : Side::ASK, px, 20));
                mine.push_back(id);
            } else if (!mine.empty()) {
                engine.cancelOrder(mine.front());
                mine.pop_front();
            }
            writeOps.fetch_add(1, std::memory_order_relaxed);
        }
    };

    auto readerFn = [&engine, &stop, &snapshots, &violations]() {
        while (!stop.load(std::memory_order_relaxed)) {
            const BookSnapshot snap = engine.getSnapshot(5);
            bool bad = false;
            for (std::size_t i = 0; i < snap.bids.size(); ++i) {
                const PriceLevel& l = snap.bids[i];
                if (!(l.price > 0.0) || !std::isfinite(l.price)) bad = true;
                if (l.totalQuantity == 0 || l.orderCount == 0) bad = true;
                if (i > 0 && !priceLt(l.price, snap.bids[i - 1].price)) bad = true;
            }
            for (std::size_t i = 0; i < snap.asks.size(); ++i) {
                const PriceLevel& l = snap.asks[i];
                if (!(l.price > 0.0) || !std::isfinite(l.price)) bad = true;
                if (l.totalQuantity == 0 || l.orderCount == 0) bad = true;
                if (i > 0 && !priceGt(l.price, snap.asks[i - 1].price)) bad = true;
            }
            if (!snap.bids.empty() && !snap.asks.empty()) {
                if (!priceLt(snap.bids[0].price, snap.asks[0].price)) bad = true;  // crossed!
                if (std::fabs(snap.spread - (snap.asks[0].price - snap.bids[0].price)) > 1e-9)
                    bad = true;
            }
            const auto bb = engine.getBestBid();
            const auto ba = engine.getBestAsk();
            if (bb && ba && !priceLt(*bb, *ba)) bad = true;
            if (bad) violations.fetch_add(1, std::memory_order_relaxed);
            snapshots.fetch_add(1, std::memory_order_relaxed);
        }
    };

    std::vector<std::thread> threads;
    for (int w = 0; w < kWriters; ++w) threads.emplace_back(writerFn, w);
    for (int r = 0; r < kReaders; ++r) threads.emplace_back(readerFn);
    std::this_thread::sleep_for(std::chrono::seconds(5));
    stop.store(true, std::memory_order_relaxed);
    for (auto& th : threads) th.join();

    CHECK(snapshots.load() > 0, "readers must have taken snapshots");
    CHECK(violations.load() == 0,
          "TORN READ detected: a reader saw an impossible book state");
    std::string why;
    CHECK(engine.engineUnsynchronized().book().validateIntegrity(&why),
          ("integrity after reader-writer run: " + why).c_str());
    std::printf("       (C3: %llu snapshots validated, %llu write ops, 0 torn reads required)\n",
                static_cast<unsigned long long>(snapshots.load()),
                static_cast<unsigned long long>(writeOps.load()));
}

// ---------------------------------------------------------------------------
// C4. DEADLOCK / LIVENESS — with coarse-grained locking this is trivially
//     satisfied and we SAY SO rather than skipping: a single lock cannot
//     deadlock with itself (never acquired recursively, never held across an
//     external call, no second lock to order against). The hammer below is a
//     belt-and-braces liveness check: 16 threads at maximum contention on
//     THREE price levels, with a timed-join watchdog.
// ---------------------------------------------------------------------------
void test4_deadlockAndLiveness() {
    std::printf("       (C4 statement: single coarse lock => deadlock with itself is\n");
    std::printf("        impossible: no recursive acquisition, never held across an\n");
    std::printf("        external call, no second lock to order against. Hammer below\n");
    std::printf("        is a liveness check, not a lock-ordering proof.)\n");

    constexpr int kThreads = 16;
    const auto kDuration = std::chrono::seconds(5);

    ConcurrentMatchingEngine engine;
    std::atomic<bool>     stop{false};
    std::atomic<uint64_t> ops{0};

    auto worker = [&engine, &stop, &ops](int w) {
        std::mt19937_64 rng(uint64_t(w) * 7 + 1);
        const uint64_t idBase = 1'000'000ULL * uint64_t(w + 1);
        uint64_t next = 0;
        std::deque<uint64_t> mine;
        while (!stop.load(std::memory_order_relaxed)) {
            const uint32_t roll = uint32_t(rng() % 100);
            if (roll < 45 || mine.size() < 64) {
                // all contention concentrated on 3 price levels, same side
                const uint64_t id = idBase + next++;
                const double px = 100.00 + double(rng() % 3) * 0.01;
                engine.submitOrder(makeLimit(id, uint64_t(w) + 1, Side::BID, px, 5));
                mine.push_back(id);
            } else if (roll < 90) {
                if (!mine.empty()) {
                    engine.cancelOrder(mine.front());
                    mine.pop_front();
                }
            } else {
                (void)engine.getSnapshot(3);  // interleave shared acquisitions
            }
            ops.fetch_add(1, std::memory_order_relaxed);
        }
    };

    std::vector<std::future<void>> futures;
    futures.reserve(kThreads);
    for (int w = 0; w < kThreads; ++w)
        futures.push_back(std::async(std::launch::async, worker, w));

    std::this_thread::sleep_for(kDuration);
    stop.store(true, std::memory_order_relaxed);

    bool allFinished = true;
    const auto deadline = Clock::now() + std::chrono::seconds(30);
    for (auto& f : futures) {
        const auto left = deadline - Clock::now();
        if (left <= std::chrono::seconds(0) ||
            f.wait_for(left) != std::future_status::ready) {
            allFinished = false;
            break;
        }
    }
    CHECK(allFinished, "possible deadlock/hang: a worker failed to finish after stop");
    if (allFinished) for (auto& f : futures) f.get();

    CHECK(ops.load() > 0, "hammer must have executed operations");
    std::string why;
    CHECK(engine.engineUnsynchronized().book().validateIntegrity(&why),
          ("integrity after contention hammer: " + why).c_str());
    std::printf("       (C4: %llu ops across 16 threads on 3 price levels, all threads joined)\n",
                static_cast<unsigned long long>(ops.load()));
}

// ---------------------------------------------------------------------------
// C5. THROUGHPUT UNDER CONTENTION — fixed total work (400,000 inserts)
//     split across 1/2/4/8/16 threads, vs. the unlocked single-threaded
//     baseline. A coarse lock is EXPECTED to plateau or degrade as threads
//     are added; the numbers are reported as measured.
// ---------------------------------------------------------------------------
void test5_throughputScaling() {
    constexpr uint64_t kTotal = 400000;

    double baselineSec = 0.0;
    {
        MatchingEngine raw;  // no lock at all
        const auto t0 = Clock::now();
        for (uint64_t i = 0; i < kTotal; ++i) {
            raw.submitOrder(makeLimit(i + 1, 1, Side::BID,
                                      90.0 + double(i % 1000) * 0.01, 10));
        }
        baselineSec = std::chrono::duration<double>(Clock::now() - t0).count();
    }
    std::printf("       threads   total ops      time (s)     inserts/sec\n");
    std::printf("       unlocked single-threaded baseline:\n");
    std::printf("       %7s %11llu  %12.3f  %14.0f\n", "-",
                static_cast<unsigned long long>(kTotal), baselineSec,
                double(kTotal) / baselineSec);
    std::printf("       locked (ConcurrentMatchingEngine):\n");

    const int threadCounts[] = {1, 2, 4, 8, 16};
    for (const int T : threadCounts) {
        ConcurrentMatchingEngine engine;
        const uint64_t per = kTotal / uint64_t(T);

        std::vector<std::thread> threads;
        threads.reserve(size_t(T));
        const auto t0 = Clock::now();
        for (int t = 0; t < T; ++t) {
            threads.emplace_back([&engine, t, per]() {
                const uint64_t base = uint64_t(t) * per;
                for (uint64_t i = 0; i < per; ++i) {
                    engine.submitOrder(makeLimit(
                        base + i + 1, uint64_t(t) + 1, Side::BID,
                        90.0 + double((i + uint64_t(t) * 37) % 1000) * 0.01, 10));
                }
            });
        }
        for (auto& th : threads) th.join();
        const double sec = std::chrono::duration<double>(Clock::now() - t0).count();

        CHECK(engine.openOrderCount() == per * uint64_t(T),
              "no orders may be lost at any thread count");
        std::string why;
        CHECK(engine.engineUnsynchronized().book().validateIntegrity(&why),
              ("integrity in scaling run: " + why).c_str());

        std::printf("       %7d %11llu  %12.3f  %14.0f\n", T,
                    static_cast<unsigned long long>(per * uint64_t(T)), sec,
                    double(per * uint64_t(T)) / sec);
    }
    std::printf("       (a plateau/decline past a few threads is the EXPECTED cost of a\n");
    std::printf("        coarse exclusive lock: writes serialize; extra threads only add\n");
    std::printf("        lock handoff and cache-line traffic. Reported, not hidden.)\n");
}

}  // namespace

int main() {
    std::printf("==============================================================\n");
    std::printf(" ORDER BOOK SIMULATOR — CONCURRENT STRESS GATE (5 tests)\n");
    std::printf(" strategy: coarse-grained std::shared_mutex wrapper\n");
    std::printf(" note: ThreadSanitizer unavailable under MSVC — see report\n");
    std::printf("==============================================================\n");

    runTest("C1. 8-thread concurrent insertion + contested duplicate id",
            test1_concurrentInsertion);
    runTest("C2. cancel-while-match (double-fill / state exclusivity)",
            test2_cancelWhileMatch);
    runTest("C3. reader-writer race (torn-read detection, 5s)",
            test3_readerWriterRace);
    runTest("C4. deadlock statement + 16-thread liveness hammer",
            test4_deadlockAndLiveness);
    runTest("C5. throughput scaling 1/2/4/8/16 threads",
            test5_throughputScaling);

    std::printf("--------------------------------------------------------------\n");
    if (g_testsFailed == 0) {
        std::printf(" CONCURRENT GATE: PASS — %d/%d tests passed\n", g_testsRun, g_testsRun);
        return 0;
    }
    std::printf(" CONCURRENT GATE: FAIL — %d of %d tests failed\n", g_testsFailed, g_testsRun);
    return 1;
}
