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
latency measurement — see §9 for what that distinction hides.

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

## 8. How to build and run

Requires CMake ≥ 3.14 and any C++17 compiler (MSVC, g++, clang). No
external dependencies.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release

# the three targets:
./build/correctness_test    # the 12-test gate (exit code 0 = all pass)
./build/order_book_sim      # the readable demo (AAPL_SIM)
./build/benchmark_main      # throughput + memory table
```

Without CMake (g++ directly):

```bash
g++ -O2 -std=c++17 -Iinclude src/*.cpp tests/correctness_test.cpp -o correctness_test
g++ -O2 -std=c++17 -Iinclude src/*.cpp examples/main.cpp -o order_book_sim
g++ -O2 -std=c++17 -Iinclude src/*.cpp benchmarks/benchmark_main.cpp -o benchmark_main -lpsapi   # -lpsapi on Windows only
```

## 9. What a production system would add (and this one honestly doesn't have)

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
