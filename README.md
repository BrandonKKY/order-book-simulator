# Limit Order Book Simulator

## 1. What this is

A standalone C++17 implementation of a limit order book with a price-time
priority matching engine — the mechanism real exchanges (NASDAQ, CME, NYSE
Arca) use to turn streams of buy and sell orders into trades and prices. It
is a **pure simulation**: no broker connection, no live market data, no
network. The emphasis is correctness: the matching logic ships behind a
12-test gate that targets the specific bugs this class of software is famous
for (fill-or-kill atomicity, stale price levels, FIFO violations), plus
throughput benchmarks and a seeded random-flow test harness.

## 2. Why order books matter

Every other project in this portfolio is a *price taker*: it assumes a market
price exists and asks what to do about it (price an option against it, size a
position around it). This project is about how that price **comes to exist**.

At almost every modern exchange, the instrument's state is a *limit order
book*: two queues of unfilled orders — bids (offers to buy) sorted from
highest price down, asks (offers to sell) sorted from lowest price up. The
gap between the best bid and best ask is the *spread*; their average is the
"price" you see quoted. A trade happens only when someone crosses the spread.

Who gets filled first is governed by **price-time priority**: better-priced
orders trade first, and among orders at the same price, whoever arrived
first trades first — strict first-in-first-out. That single rule is why
queue position is worth money, why exchange latency arms races exist, and
why "the price" is really the visible edge of two constantly churning queues.
Implementing the rule exactly — never approximately — is the whole game here.

## 3. Architecture

```
                     +-------------------+
   seeded random     |  MarketSimulator  |   (test harness only —
   order flow  ----> |                   |    NOT a microstructure model)
                     +---------+---------+
                               | Order (LIMIT / MARKET / CANCEL)
  examples/main.cpp            v
  ---------------->  +-------------------+     MatchResult
                     |  MatchingEngine   | --> { trades[], remainingOrder,
                     |  price-time FIFO, |       wasRejected + reason }
                     |  IOC / FOK / STP  |
                     +---------+---------+
                               | add / cancel / modify / fillFront
                               v
                     +-------------------+
                     |     OrderBook     |  bids: map<price, FIFO list, greater>
                     |                   |  asks: map<price, FIFO list, less>
                     |                   |  index: unordered_map<id, locator>
                     +---------+---------+
                               | Trade tape, BookSnapshots
                               v
                     +-------------------+
                     | OrderFlowMetrics  |  OFI, VWAP, TWAP,
                     |                   |  spread history, market impact
                     +-------------------+
```

## 4. The matching rules, in plain English

**Price-time priority.** Think of each price as a checkout lane and each
order as a person in line. A better price is a lane that gets served first;
within a lane, it is strictly first-come-first-served. The engine never
serves person #2 before person #1 in the same lane — test 1 exists purely
to prove that.

**Market vs. limit.** A *limit* order says "I'll trade, but only at this
price or better"; whatever can't trade immediately waits in line. A *market*
order says "trade now at whatever the book offers"; it never waits in line —
whatever can't fill immediately is thrown away.

**IOC (Immediate-or-Cancel).** "Fill what you can right now, cancel the
rest." An IOC order never rests in the book, even for an instant.

**FOK (Fill-or-Kill).** "Fill *all* of it right now, or do nothing at all."
The dangerous half is *do nothing*: a correct engine checks whether the full
amount is reachable **before** executing anything. A buggy engine trades
part of the order and then cancels — those partial trades are real and
wrong. Test 4 checks both halves.

**Self-trade prevention.** If a firm's buy order would hit its own sell
order, the engine cancels the incoming (newer) order instead of printing a
trade — a firm trading with itself is at best meaningless volume and at
worst market manipulation (wash trading). Real exchanges offer variants:
cancel-newest (used here), cancel-oldest, or shrink both orders.

## 5. Key data structures

| Structure | Choice | Why |
|---|---|---|
| Price levels | `std::map<double, Level>` (bids with `std::greater`, asks with `std::less`) | Matching, snapshots, and spread all need levels *in price order*. A hash map has O(1) lookup but would need a full sort on every read — strictly worse. With a sorted map, best price is `begin()` (O(1)), level insert/erase is O(log L), and L (distinct prices) stays small. |
| Orders within a level | `std::list<Order>` FIFO | Arrival order = queue order = time priority. Chosen over `std::queue` deliberately: cancels must erase from the *middle* of a level in O(1), and the ID index needs iterators that stay valid as neighbors come and go. `std::queue` provides neither. |
| Order lookup | `std::unordered_map<orderId, {side, price, list iterator}>` | O(1) average cancel/modify. The stored price makes empty-level cleanup O(log L). |
| Level aggregate | cached `totalQty` per level | O(depth) snapshots. The integrity audit re-sums it every time — a silently drifting cache is a classic book bug. |

**Prices are `double` — a documented simplification.** Production engines use
fixed-point integers (price in ticks) because doubles make exact equality
unreliable and exchange ticks are exact decimal increments. Mitigations here:
every price comparison goes through an epsilon helper (`Types.hpp`), and all
generated prices snap to a tick grid so identical prices are bitwise-identical
map keys.

## 6. Correctness verification — the 12-test gate

`tests/correctness_test.cpp` prints PASS/FAIL per test and **exits non-zero
if any test fails** (same gate pattern as the options pricer's 47-check
convergence suite). What each test proves:

| # | Property |
|---|---|
| 1 | Price-time priority: oldest order at a price always fills first; newest untouched by a partial sweep |
| 2 | Spread and mid arithmetic (bid 99 / ask 101 ⇒ 2.0 / 100.0) |
| 3 | Market order bigger than the book: partial fill, remainder cancelled (IOC), never rests |
| 4 | FOK atomicity both ways — feasible fills 100%; infeasible produces **zero** trades (the classic bug) |
| 5 | A cancelled order can never trade |
| 6 | Modify is reduce-only; size increases rejected (would forfeit time priority) |
| 7 | Self-trade prevention: aggressor cancelled, no trade, resting order untouched |
| 8 | IOC with no liquidity cancels immediately; MARKET+GTC rejected as undefined |
| 9 | A fully consumed price level vanishes from the map, snapshot, and best-price queries |
| 10 | VWAP (and TWAP) match hand-calculated values exactly |
| 11 | Order Flow Imbalance sign and magnitude on a known arrival sequence |
| 12 | Stress: 10k inserts + 5k random cancels + 1k market orders, then a deep audit — no orphans, exact aggregates, FIFO intact, no empty levels, book never crossed |

Actual output (MSVC 19.51, x64 Release, 2026-07-09):

```
=========================================================
 ORDER BOOK SIMULATOR — CORRECTNESS GATE (12 tests)
=========================================================
[PASS] 1.  price-time priority (FIFO at equal price)
[PASS] 2.  spread & mid calculation
[PASS] 3.  market order partial fill (IOC remainder)
[PASS] 4.  FOK atomicity (feasible + infeasible)
[PASS] 5.  cancel removes from book
[PASS] 6.  modify is reduce-only
[PASS] 7.  self-trade prevention (cancel-newest)
[PASS] 8.  IOC immediate cancel / MARKET+GTC reject
[PASS] 9.  price level cleanup
[PASS] 10. VWAP vs hand calculation
[PASS] 11. order flow imbalance sign & magnitude
       (stress: 9136 trades, 214 resting orders, 1146 cancels ok)
[PASS] 12. large book stress + integrity audit
---------------------------------------------------------
 GATE: PASS — 12/12 tests passed
```

Exit code 0. One test was *strengthened* during verification: the stress
test's first run ended with an empty book (the market-order sweep consumed
everything), which made the final integrity audit trivially true. Test 12
now audits at all three phases — after inserts, after cancels, after market
orders — and requires the final audit to run against a populated book.

## 7. Benchmarks

`benchmarks/benchmark_main.cpp` measures, single-threaded, Release build:

- limit order insertion throughput (1,000,000 resting orders)
- cancel throughput (1,000,000 cancels in random order)
- matching throughput — fills/second for market orders and for aggressive
  (crossing) limit orders sweeping a 100,000-order book
- process memory at 10k / 100k / 1M resting orders, with bytes-per-order

This is a **software benchmark** (wall-clock `std::chrono`), not an HFT
latency measurement — see §10 for what that distinction hides. Per-operation
latency percentiles (p50/p99/p99.9) are covered separately in §8's
`latency_benchmark`.

Actual output — Intel Core i7-14700HX, 32 GB RAM, Windows 11,
MSVC 19.51 x64 `/O2` Release, single thread (2026-07-09):

```
 benchmark                                      operations   time (s)       throughput
 ------------------------------------------ -------------- ---------- ----------------
 limit order insertion                           1,000,000      0.294     3,402,815 /s
 order cancellation (random order)               1,000,000      0.454     2,203,162 /s
 matching: market orders (fills/s)                 100,000      0.048     2,093,710 /s
 matching: crossing limit orders (fills/s)         100,000      0.032     3,142,549 /s

 memory usage (process private bytes above pre-insert baseline)
 resting orders            private bytes    bytes/order
 -------------------- ------------------ --------------
 10,000                        2,928,640            292
 100,000                      20,230,144            202
 1,000,000                   184,524,800            184
```

Roughly: ~3.4M inserts/s, ~2.2M cancels/s, 2–3M fills/s while matching, and
~184 bytes per resting order at scale (the Order struct plus list node, map
share, and ID-index entry). Numbers are machine-dependent; treat them as
demonstrating the data structure's asymptotics, not absolute performance.

## 8. Concurrency & thread safety

The engine ships in two forms: the single-threaded `MatchingEngine`
(unchanged — zero lock overhead for callers that don't need threads) and
`ConcurrentMatchingEngine`, a coarse-grained thread-safe wrapper: one
`std::shared_mutex`, writes exclusive, reads shared.

**Why coarse-grained.** Matching is a multi-level transaction: one market
order sweeps many price levels and updates the ID index, level aggregates,
trade tape, and clock as a unit, and the FOK feasibility pre-check is
check-then-act across an unbounded set of levels. Per-level locks would have
to hold every crossed level plus both side maps plus the index, in a global
order, for the whole operation — "fine-grained" in name only, with deadlock
risk added. One lock gives a one-paragraph correctness argument instead:
every write is exclusive and every read is shared, so every observable state
is a state that existed between two complete operations — torn reads are
impossible by construction. (Real venues sidestep this architecturally: one
single-writer matching thread per instrument fed by lock-free queues,
LMAX-style — see §10.)

**Concurrent correctness gate** (`concurrent_stress_test` — 5/5 PASS, exit 0;
also 5/5 clean under AddressSanitizer):

| # | Test | Result |
|---|------|--------|
| C1 | 8 threads × 10,000 inserts at overlapping price levels, plus all 8 threads racing to claim the *same* order id | 80,001 resting exactly, 1 contested-id winner, integrity audit clean — no lost or duplicated orders |
| C2 | cancel-while-match: one thread sweeps with market orders while another hammers cancels (100,000 ops) | 31,578 filled + 28,422 cancelled = 60,000 exactly — every order reached exactly one final state; zero double-fills; zero use-after-free (ASan-clean) |
| C3 | 8 snapshot readers vs 4 writers for 5 seconds | 1,823,712 snapshots validated against 5.8M writes — zero torn reads (no crossed book, no zero-quantity level, no non-monotone ladder) |
| C4 | deadlock | trivially impossible with one lock (stated explicitly, not skipped: no recursive acquisition, never held across an external call, no second lock to order against) — plus a 16-thread, 5.4M-op max-contention liveness hammer; all threads joined |
| C5 | throughput scaling at 1/2/4/8/16 threads | table below |

**Throughput under contention — the honest coarse-lock number** (400,000
inserts, fixed total work, i7-14700HX, MSVC /O2):

| threads | inserts/sec |
|--------:|------------:|
| unlocked single-threaded baseline | 2,603,807 |
| 1 (locked) | 2,592,568 |
| 2 | 2,377,847 |
| 4 | 2,171,502 |
| 8 | 1,791,457 |
| 16 | 500,521 |

Uncontended, the lock costs about 0.4%. Beyond that, adding threads makes
things *worse*, not better — at 16 threads the locked engine runs 5× slower
than one thread alone, because writes serialize on the exclusive lock and
extra threads contribute only lock handoff and cache-line traffic. That is
the fundamental coarse-lock tradeoff, reported rather than hidden. The fix
is architectural (single-writer per instrument, or per-level locking with
its own complexity bill), not a faster mutex.

**Latency percentiles** (`latency_benchmark`: 100,000 single-operation
samples per scenario, first 1,000 ops discarded as warm-up, exact
sorted-array percentiles, measured clock granularity 100 ns):

| INSERT, ns | p50 | p95 | p99 | p99.9 | max |
|---|--:|--:|--:|--:|--:|
| single-threaded (no lock) | 200 | 400 | 600 | 32,100 | 3,765,500 |
| locked, uncontended | 200 | 400 | 600 | 28,200 | 3,547,900 |
| locked, 3 contending writers | 300 | 600 | 17,800 | 499,900 | 9,031,800 |

| MATCH (market order, 10 fills/op), ns | p50 | p95 | p99 | p99.9 | max |
|---|--:|--:|--:|--:|--:|
| single-threaded (no lock) | 3,100 | 4,700 | 7,400 | 19,300 | 53,437,700 |
| locked, uncontended | 3,100 | 4,200 | 6,400 | 18,100 | 53,123,200 |
| locked, 3 contending writers | 4,600 | 7,400 | 155,400 | 759,400 | 6,203,900 |

(The CANCEL table follows the same pattern — run `latency_benchmark` for all
three.) How to read this: uncontended locking is invisible at the median —
differences are below the 100 ns clock tick, and cells where "locked" appears
marginally *faster* than unlocked are measurement noise, not magic.
Contention is a **tail** phenomenon: p50 barely moves while p99/p99.9 blow
out 25–500× as the measured thread queues behind other writers. Max values
include OS scheduler noise (no core pinning) — that's methodology, stated,
not excused.

**Sanitizers, honestly.** The concurrent gate runs clean under
AddressSanitizer (`-DLOB_ENABLE_ASAN=ON`) — that covers the use-after-free
class. ThreadSanitizer is **not supported by MSVC**, the toolchain used
here, so these tests prove the absence of *observed* failures plus a
by-construction linearization argument — not a TSan-verified absence of data
races. TSan under clang/gcc (a Linux CI job) is the named next step, because
TSan flags racy accesses even on runs where the race causes no visible
failure.

## 9. How to build and run

Requires CMake ≥ 3.14 and any C++17 compiler (MSVC, g++, clang). No
external dependencies.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release

# the five targets:
./build/correctness_test         # the 12-test gate (exit code 0 = all pass)
./build/concurrent_stress_test   # the 5-test concurrency gate (exit 0 = pass)
./build/order_book_sim           # the readable demo (AAPL_SIM)
./build/benchmark_main           # throughput + memory table
./build/latency_benchmark        # per-op latency percentiles (ST vs locked)

# optional sanitizer builds:
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Release -DLOB_ENABLE_ASAN=ON   # MSVC & clang/gcc
cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=Release -DLOB_ENABLE_TSAN=ON   # clang/gcc only
```

Without CMake (g++ directly):

```bash
g++ -O2 -std=c++17 -Iinclude src/*.cpp tests/correctness_test.cpp -o correctness_test
g++ -O2 -std=c++17 -Iinclude src/*.cpp tests/concurrent_stress_test.cpp -o concurrent_stress_test -pthread
g++ -O2 -std=c++17 -Iinclude src/*.cpp examples/main.cpp -o order_book_sim
g++ -O2 -std=c++17 -Iinclude src/*.cpp benchmarks/benchmark_main.cpp -o benchmark_main -lpsapi   # -lpsapi on Windows only
g++ -O2 -std=c++17 -Iinclude src/*.cpp benchmarks/latency_benchmark.cpp -o latency_benchmark -pthread
```

## 10. What a production system would add (and this one honestly doesn't have)

This simulator is optimized for *demonstrable correctness*, not speed. A real
exchange-facing or HFT-grade engine adds, roughly in order of impact:

- **Fixed-point integer prices** — exact tick arithmetic instead of doubles
  with an epsilon (the first thing to change; see §5).
- **Pre-allocated pools + intrusive lists** — no `new` on the hot path, no
  pointer-chasing through `std::list` nodes scattered across the heap;
  arrays indexed by tick offset instead of a red-black tree.
- **Lock-free / single-writer architecture** — real engines pin one thread
  per instrument and pass messages through lock-free ring buffers
  (LMAX Disruptor pattern) instead of taking locks.
- **Kernel bypass networking** — market data and orders via
  Solarflare/OpenOnload, DPDK, or raw verbs, skipping the OS network stack
  entirely; microseconds matter.
- **FPGA / hardware acceleration** — top-tier firms parse market data and
  even run risk checks in hardware, tick-to-trade under a microsecond. A
  software engine like this one lives in the tens-of-nanoseconds-to-
  microseconds-per-operation world at best.
- **Co-location** — the biggest latency win is physical: your server in the
  exchange's data center, a cable-length from the matching engine.
- **Determinism + replay** — production engines journal every input so any
  book state can be replayed bit-for-bit for regulators and debugging.

None of that changes the *rules* implemented here — price-time priority,
IOC/FOK semantics, and self-trade prevention are identical at every scale.
That is exactly why the correctness gate, not the throughput number, is the
headline of this project.
