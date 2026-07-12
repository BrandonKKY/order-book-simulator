# PROGRESS REPORT — Limit Order Book Simulator

**Date:** 2026-07-09 (verification session)
**Status: VERIFIED — all three targets build clean (MSVC 19.51 /W4),
correctness gate 12/12 PASS (exit 0), demo runs end-to-end, benchmarks
recorded. One weakness found and fixed during verification (§5.1). Ready
to publish (§6).**

---

## 1. Pre-documentation (written before code)

This section was written before the first line of C++ existed. The point is to
prevent the silent-failure trap this class of problem is famous for: a matching
engine that compiles, runs, produces trades — and matches in the wrong order.

### 1.1 Data structure decisions

**Price levels: `std::map` (red-black tree), NOT `std::unordered_map`.**

- Bids: `std::map<double, Level, std::greater<double>>` — best (highest) bid is `begin()`.
- Asks: `std::map<double, Level, std::less<double>>` — best (lowest) ask is `begin()`.

Why an ordered map despite O(log L) lookup vs. a hash map's O(1):
the three hottest read paths — matching (walk levels best-first), snapshots
(top-N levels sorted), and spread (best bid/ask) — all need **ordered
iteration by price**. With `unordered_map` every one of those reads would
require collecting and sorting keys: O(L log L) per read. With `map`,
best-price access is O(1) (`begin()`), ordered walks are free, and
insert/erase of a level is O(log L), where L = number of distinct price
levels (typically small: hundreds, not millions).

**Within a price level: `std::list<Order>` (FIFO), NOT `std::queue<Order>`.**

This is a deliberate deviation from the suggested `std::queue`, made for a
correctness-critical reason: **O(1) cancel requires erasing an order from the
middle of a level's queue, and requires an iterator that stays valid while
neighbors are inserted/erased.** `std::queue` supports neither (no mid-queue
erase, no stable iterators — a cancel would be O(k) with full re-queue churn).
`std::list` gives:
- O(1) append at back (arrival = tail ⇒ FIFO time priority preserved),
- O(1) erase anywhere given an iterator (cancel),
- iterator stability under all other insertions/erasures (required for the ID index below).

Order structs are small (~72 bytes), so the list's pointer-chasing cost is
acceptable for a simulator; a production engine would use an intrusive
doubly-linked list over a pre-allocated order pool for cache locality.

**Order ID index: `std::unordered_map<uint64_t, Locator>`** where
`Locator = {side, price, list-iterator}`. This gives O(1) average lookup for
cancel/modify, and the stored price makes price-level cleanup O(log L).

**Per-level cached aggregate (`totalQty`)** so snapshots are O(depth), not
O(orders at level). The correctness tests verify the cache never drifts from
the true sum (a classic silent-corruption bug).

**Complexity summary**

| Operation            | Cost                           |
|----------------------|--------------------------------|
| add (new level)      | O(log L)                       |
| add (existing level) | O(log L) find + O(1) append    |
| cancel               | O(1) avg lookup + O(1) unlink + O(log L) empty-level erase |
| modify (reduce)      | O(1) avg                       |
| best bid/ask/spread  | O(1)                           |
| match one resting order | O(1) + O(log L) when a level empties |
| snapshot depth d     | O(d)                           |

**Prices are `double` — with a documented caveat.** A production system uses
fixed-point integers (price in ticks) because doubles make exact equality
unreliable (100.10 has no exact binary representation) and exchanges define
ticks as exact decimal increments. Mitigations here: an epsilon comparison
helper (`priceEq/priceLt/...`, ε = 1e-9) used for every price *comparison* in
matching, and all generated prices snapped to a tick grid so map *keys*
collide exactly. This is documented in `Types.hpp`.

### 1.2 The matching algorithm (price-time priority), stated before implementation

An incoming ("aggressing") order matches against the opposite side of the book
under two nested priorities:

1. **Price priority** — best price first: an incoming BUY hits the lowest ask;
   an incoming SELL hits the highest bid.
2. **Time priority** — within one price level, strict FIFO by arrival. The
   front of the level's list is always the oldest live order. An older order
   is never skipped to fill a newer one at the same price.

Match loop (one iteration per resting order consumed):

a. Look at the oldest order at the best opposite price level.
b. Stop if there is none, or (limit orders only) that level no longer crosses
   the aggressor's limit (BID crosses asks priced at-or-below its limit; ASK
   crosses bids priced at-or-above).
c. **Self-trade prevention**: if the resting order belongs to the same
   participant, cancel the aggressor's remainder (cancel-newest policy; real
   exchanges also offer cancel-oldest and decrement-and-cancel).
d. Trade `min(aggressor remaining, resting remaining)` at the **resting
   order's price** — the maker sets the price; the aggressor receives any
   price improvement.
e. Fully-filled resting orders are popped; **emptied price levels are erased
   immediately** (leaving them behind is one of the two classic bugs).

Remainder handling:

| Order            | Remainder behavior |
|------------------|--------------------|
| LIMIT GTC        | rests on the book at its limit price |
| LIMIT IOC        | cancelled — never rests |
| LIMIT FOK        | all-or-nothing: feasibility checked **before any fill** |
| MARKET IOC       | fill what the book has, cancel the rest — never rests |
| MARKET FOK       | all-or-nothing against the whole book, same pre-check |
| MARKET GTC       | **rejected** with a clear reason: a market order can never rest, so "good till cancelled" is undefined |

The FOK pre-check walks the book and sums reachable liquidity **without
mutating anything**; only if the full quantity is reachable does matching
begin. The pre-check is STP-aware: liquidity sitting behind a same-participant
order does not count, because the walk would cancel the aggressor before
reaching it. (The classic FOK bug — generate partial trades, then cancel — is
explicitly tested.)

### 1.3 Correctness properties to verify (listed before the tests were written)

P1. **Price-time priority**: three same-price orders T1,T2,T3; a partial
    market fill must consume T1 fully first, then T2 partially, T3 untouched.
P2. **Spread/mid arithmetic**: bid 99 / ask 101 ⇒ spread 2.0, mid 100.0.
P3. **Market partial fill**: market order bigger than the book fills what
    exists, remainder is cancelled (IOC), never rests.
P4. **FOK atomicity, both directions**: feasible FOK fills 100%; infeasible
    FOK produces **zero** trades (not "some trades then cancel").
P5. **Cancel removes liquidity**: cancelled order can never trade afterward.
P6. **Modify is reduce-only**: 100→50 succeeds and 50 remains; 50→150 is
    rejected (a size increase would have to forfeit time priority — real
    exchanges treat it as cancel/replace, sending you to the back of the queue).
P7. **Self-trade prevention**: same participant on both sides ⇒ aggressor
    cancelled, no trade, resting order untouched.
P8. **IOC never rests**: IOC with no matching liquidity ⇒ immediate cancel,
    empty book.
P9. **Price-level cleanup**: a fully consumed level disappears from the map,
    the snapshot, and best-price queries.
P10. **VWAP** matches a hand calculation exactly.
P11. **OFI** sign and magnitude match a hand-built arrival sequence.
P12. **Large-scale internal consistency** after 10k inserts + 5k random
     cancels + 1k market orders: no orphaned index entries, every resting
     order genuinely reachable at its correct price level, cached level
     quantities equal true sums, FIFO preserved within levels, no empty
     levels, book never crossed (best bid < best ask), trade count non-zero.

---

## 2. Build status

**ALL THREE TARGETS COMPILE CLEAN.** Toolchain: MSVC 19.51.36246 (Visual
Studio 18 Community), x64, Ninja generator, Release `/O2`, library built at
`/W4` — **zero code warnings** (the only build noise is CMake's default
`/W3` being overridden by our `/W4`, which is cosmetic).

One environment note, not a code issue: configuring from a plain shell let
CMake find `cl.exe` without the VS environment, so the first compile failed
with "cannot open include file: 'cstdint'" (no INCLUDE paths). Fix:
configure/build inside a `vcvars64.bat` environment (or use a VS generator
with a CMake new enough to know VS 18). No source changes were needed.

## 3. Correctness test results

**12/12 PASS, exit code 0.** Actual output (MSVC 19.51 x64 Release):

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

P1–P12 from §1.3 map to tests 1–12 one-to-one (test 4 splits into feasible /
infeasible FOK; test 8 also covers the MARKET+GTC rejection). The matching
logic itself needed **no fixes** — the first-ever run of the gate was 12/12.
One test was found to be weaker than intended and was strengthened, not
weakened (§5.1). The demo (`order_book_sim`) also runs end-to-end: correct
sweeps, level cleanup, cancel, reduce-only modify, sane VWAP/OFI, and the
2,000-operation seeded simulator run finishes with `integrity check: OK`
(882 trades, 649 resting orders, 27 levels per side).

## 4. Benchmark results

Machine: Intel Core i7-14700HX, 32 GB RAM, Windows 11; MSVC 19.51 x64 `/O2`
Release, single thread. Actual `benchmark_main` output:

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

~3.4M inserts/s, ~2.2M cancels/s, 2–3M fills/s, ~184 bytes/order at 1M
resting orders. Bytes/order falling with scale is expected: fixed overheads
(map nodes for price levels, hash table buckets) amortize across more orders.

## 5. Red flags

1. **Real issue found during verification — a trivially-passing audit.**
   The stress test's first run ended with **0 resting orders**: the 1,000
   market orders (sized ×5) swept the book empty, so the final integrity
   audit ran against an empty book, where it passes vacuously. That is a
   test weakness of exactly the "silent decoration" kind this project is
   supposed to avoid. Fix (strengthening, not weakening): test 12 now runs
   the deep audit at **all three phases** (after 10k inserts, after 5k
   cancels, after 1k market orders), requires the book to be populated at
   the first and last audit, and sizes market flow so it sweeps hard without
   exhausting the book (final state: 214 resting orders, 9,136 trades).
   Re-run: 12/12 PASS.

2. **The two classic bugs are now proven absent at runtime, not just
   designed against.** FOK partial-fill trap: the mutation-free, STP-aware
   feasibility walk (`OrderBook::quantityAvailableFor`) runs before any
   fill; test 4b confirms an infeasible FOK puts zero trades on the tape.
   Price-level cleanup: levels are erased at the single point where they can
   empty (`fillFrontOn` / `removeFromSide`); tests 9 and 12 confirm it,
   including under stress. The matching engine itself required **zero
   fixes** across the entire verification session.
3. **STP inside the match loop vs. the FOK pre-check must agree.** Both stop
   at the first same-participant order, so a passed pre-check can't be
   ambushed mid-match. This coupling is deliberate but subtle — if either
   side is ever edited, the other must move with it (noted in comments).
4. **Doubles as map keys.** Comparisons are epsilon-guarded, but map keys
   use exact doubles by design; correctness relies on prices being generated
   on a tick grid (the simulator snaps; hand-written tests use exact
   literals). A malicious off-grid price could create a near-duplicate
   level. Fixed-point ticks are the real fix — documented, not implemented.
5. **Deviation from the spec's `std::queue`:** `std::list` per level, chosen
   so cancel is O(1) with stable iterators (§1.1). This is an improvement,
   but it is a deviation and is flagged as such.
6. **Simulator reproducibility is per-toolchain** — C++ `<random>`
   distributions aren't bit-identical across standard libraries. Documented
   in the header.

## 6. CEO decision points

**Ready to publish.** The verification session is complete and every claim
in the README is backed by output actually produced on this machine: clean
/W4 build, 12/12 gate (exit 0), end-to-end demo, benchmark table. The
standard matches the rest of the portfolio (options pricer 47/47, risk layer
7/7) — including the "found something real during testing" part: the
trivially-passing stress audit (§5.1) was caught and the test strengthened,
which is documented rather than hidden. Sister-repo check: the QuantBot
repo's regression gates were confirmed untouched (its `src/`, `include/`,
and `CMakeLists.txt` are clean in git; only unrelated local settings and a
pre-existing dirty submodule differ).

## 7. Recommended next steps

1. `git init`, first commit, push to GitHub with topics
   (`cpp17`, `order-book`, `matching-engine`, `market-microstructure`).
   Add a `.gitignore` for `build/`.
2. Optional CI: a GitHub Actions job that builds and runs
   `correctness_test` on push (ubuntu + windows) would make the gate
   self-enforcing and prove the code is not MSVC-only.
3. Optional hardening, post-publish: fixed-point tick prices, order-pool
   allocator + intrusive lists, a replay journal — each is a natural
   follow-up commit that shows production awareness (README §10).

---

# Session: Concurrent Order Book (2026-07-11)

**Written in two passes, same discipline as the original build: §S0 is
pre-documentation, committed before any concurrency code existed; the
numbered results sections below it are filled in only from actual runs.**

## S0. Pre-documentation (written before any code)

### S0.1 Where the single-threaded design breaks under concurrent access

None of the core structures tolerate even one unsynchronized concurrent
writer. Specifically:

- **Price-level maps (`bids_`/`asks_`, `std::map`)** — insert/erase triggers
  red-black-tree rebalancing (node rotations). Two interleaved writers can
  corrupt the tree; a reader walking a half-rotated subtree can crash, loop
  forever, or silently return the wrong best price.
- **Per-level FIFO queues (`std::list<Order>`)** — concurrent `push_back`
  interleaves next/prev pointer writes: a lost order (the classic lost
  update) or a broken list.
- **Order-ID index (`std::unordered_map`)** — an insert can trigger a rehash
  that moves every bucket while another thread reads or erases:
  use-after-free, or two threads both "successfully" inserting the same id.
- **Cached level aggregate (`Level::totalQty`)** — `+=`/`-=` are
  read-modify-write, not atomic; two concurrent fills lose one update and the
  aggregate silently drifts from the true sum (exactly the corruption the
  integrity audit exists to catch).
- **Engine state** — `clock_++` (duplicate timestamps ⇒ FIFO ambiguity),
  `nextTradeId_++` (duplicate trade ids), `seenIds_.insert` (duplicate order
  ids admitted), `tradeLog_.push_back` (vector reallocation race ⇒ torn tape).
- **Compound check-then-act sequences** — worse than any single structure:
  the FOK pre-check walks the book, then the fill loop trusts that answer. A
  concurrent cancel between check and act turns a "feasible" FOK into a
  partial fill — precisely the atomicity bug the single-threaded design
  eliminated. Likewise the match loop's `frontOrder()` peek →
  `fillFront()` act: the peeked order could be cancelled in between
  (use-after-free / double-fill).

### S0.2 Concurrency strategy: coarse-grained, one `std::shared_mutex`

**Chosen:** a wrapper class `ConcurrentMatchingEngine` owning the existing
`MatchingEngine` plus one `std::shared_mutex`. Writes (submit/cancel/modify)
take exclusive ownership; reads (snapshot, best bid/ask, counts, integrity
audit) take shared ownership. The existing classes are not modified at all.

Why not the alternatives:

- **Fine-grained (per-price-level locks):** matching is a multi-level
  transaction. One market order sweeps many levels and mutates both maps, the
  ID index, level aggregates, the trade tape, and the clock; the FOK
  pre-check is check-then-act across an unbounded, price-dependent set of
  levels. Under per-level locks that means acquiring every crossed level plus
  both maps plus the index, in a global order, for the whole operation — at
  which point "fine-grained" has become a slower, deadlock-prone coarse lock,
  and the correctness argument (the point of this portfolio piece) rests on
  lock-ordering reasoning smeared across every operation.
- **Lock-free:** a lock-free limit order book is a research project in its
  own right, and the honest production answer is not a cleverer book anyway —
  real venues make the matching path single-writer per instrument (one
  matching thread fed by lock-free queues, LMAX-style) precisely so the book
  never needs concurrent writers. Documented in the README rather than
  half-built here.

Why `std::shared_mutex` rather than plain `std::mutex`: the reader-writer
test (8 snapshot readers vs 4 writers) models a realistic monitoring
workload, and shared ownership lets readers overlap instead of queueing
behind each other. Trade-off stated plainly: `shared_mutex` is more expensive
than `std::mutex` uncontended, and write throughput serializes regardless —
the scaling test is expected to show a plateau or decline past a few threads,
and that number will be reported as measured, not hidden.

**The correctness argument (why coarse wins for this project):** every
mutation happens under exclusive ownership and every read under shared
ownership, so every observable state is a state that existed between two
complete operations. Torn reads (crossed book, drifted aggregates,
half-applied fills, partial FOK) are impossible by construction, and the
12-test single-threaded gate transfers to the concurrent engine verbatim.

**Zero cost to single-threaded users:** the wrapper lives in its own header;
`correctness_test`, `order_book_sim`, and `benchmark_main` compile against
exactly the code they always used — no flag, no lock on their hot path.

### S0.3 Races to be tested (declared before the tests were written)

- **C1 — concurrent same-level inserts:** 8 threads × 10,000 orders into
  overlapping price levels, plus all 8 threads racing to submit the SAME
  order id once. Detects lost list nodes, lost/duplicated index entries,
  duplicate-id admission. Pass = exactly 80,000 + 1 resting, every id
  present, exactly one winner of the contested id, integrity audit clean.
- **C2 — cancel-while-match:** one thread sweeps with market orders while
  another hammers cancels on the same resting ids (100,000 ops total).
  Detects double-fill (an id trading more quantity than it ever had),
  fill/cancel state confusion (an id both fully filled AND successfully
  cancelled), use-after-free. Invariants: per-id traded qty ≤ original qty;
  successful cancel ⇒ traded < original and never resting afterward.
- **C3 — torn reads:** 8 readers snapshotting continuously against 4 writers
  for 5 seconds. A torn read shows an impossible state: crossed book
  (bid ≥ ask), non-monotone ladder, zero-quantity level, non-finite price.
  Pass = zero violations across all snapshots taken.
- **C4 — deadlock:** with one lock, deadlock against itself is impossible
  (never acquired recursively, never held across an external call, no second
  lock to order against) — stated explicitly per the brief, plus a 16-thread
  maximum-contention hammer on three price levels with a timed-join watchdog
  as a liveness check.
- **C5 — scaling under contention:** fixed-total-work insert throughput at
  1/2/4/8/16 threads vs the unlocked single-thread baseline. A measurement,
  not a pass/fail race test; the expected coarse-lock plateau/degradation
  will be reported as measured.

### S0.4 Sanitizer plan

ThreadSanitizer requires clang/gcc; **MSVC (this toolchain) does not support
TSan**, so the stress tests prove absence of *observed* failures, not absence
of all data races — that limitation will be stated in the results, along with
what TSan would have added (it flags racy memory accesses even on runs where
the race produced no visible failure). AddressSanitizer IS supported by MSVC
(`/fsanitize=address`); an ASan build of the concurrent stress gate will be
attempted for the use-after-free claims in C2, and its outcome reported
either way.

---

## 1. Concurrency strategy chosen and why

As pre-committed in §S0.2: coarse-grained, one `std::shared_mutex`, wrapper
class `ConcurrentMatchingEngine` (new header, ~180 lines, mostly
documentation). Writes exclusive, reads shared. **The existing single-threaded
sources were not modified at all** — the only changed existing file is
CMakeLists.txt (new targets + sanitizer options) plus a one-word section
renumbering in a benchmark comment. Single-threaded users pay zero lock
overhead because the lock lives in a separate class they never instantiate.

## 2. Race conditions tested — all pass

`concurrent_stress_test`: **5/5 PASS, exit 0** (normal build AND ASan build).

- **C1 (lost inserts / duplicate admission): PASS** — 8 threads × 10,000
  inserts at overlapping levels ⇒ exactly 80,001 resting (80,000 + the one
  contested-id winner), all 80,000 ids present, exactly **1** of 8 threads won
  the deliberately contested duplicate id, integrity audit clean.
- **C2 (double-fill / fill-cancel exclusivity / UAF): PASS** — 100,000 ops of
  simultaneous market-sweep vs cancel-hammer. Final tally reconciles exactly:
  31,578 orders fully filled + 28,422 successfully cancelled = 60,000 = the
  entire prefill; zero orders traded more than their original quantity; zero
  orders both fully filled and successfully cancelled; zero cancelled orders
  still resting; audit clean. (ASan run reconciled too: 26,185 + 33,815 =
  60,000 — different interleaving, same invariants.)
- **C3 (torn reads): PASS** — 1,823,712 snapshots validated against 5,816,636
  concurrent write ops over 5 s: zero crossed books, zero non-monotone
  ladders, zero zero-quantity levels, zero non-finite prices.
- **C4 (deadlock/liveness): PASS** — deadlock is trivially impossible with a
  single lock (stated in the test output, per the brief, rather than
  skipped); the 16-thread max-contention hammer (5.4M ops on three price
  levels, exclusive+shared interleaved) joined cleanly under a 30 s watchdog.

## 3. Sanitizer results

- **AddressSanitizer (MSVC `/fsanitize=address`): full concurrent gate 5/5,
  exit 0, zero ASan reports.** This covers the use-after-free class in the
  cancel-while-match path specifically. (Build note: MSVC warns C5072 —
  ASan without debug info — harmless here; add `/Zi` for symbolized reports.)
- **ThreadSanitizer: NOT RUN — MSVC does not support TSan.** Stated
  consequence: these results prove absence of *observed* failures plus a
  by-construction linearization argument (every write exclusive, every read
  shared ⇒ no unsynchronized access to shared state exists in the wrapper
  design). They are NOT equivalent to a TSan pass, which would flag racy
  accesses even on runs where the race produced no visible failure. The
  gap-closer is a Linux CI job with clang/gcc and `-DLOB_ENABLE_TSAN=ON`
  (option already wired into CMake).

## 4. Throughput scaling — honest numbers

400,000 inserts, fixed total work, i7-14700HX, MSVC /O2, normal build:

| threads | inserts/sec |
|--------:|------------:|
| unlocked ST baseline | 2,603,807 |
| 1 (locked) | 2,592,568 |
| 2 | 2,377,847 |
| 4 | 2,171,502 |
| 8 | 1,791,457 |
| 16 | 500,521 |

Two honest observations: (1) uncontended lock overhead is ~0.4% — cheap;
(2) **scaling is negative**: 16 threads run 5× slower than 1. Expected and
by design of the coarse lock — writes serialize, so extra threads add only
lock handoff and cache-line traffic. This is the documented cost of choosing
the provable design; the fix is architectural (single-writer per instrument),
not a faster mutex.

Reconciliation note: the 2.6M/s baseline here is *engine* submissions
(validation + duplicate-id tracking + match check per order), while the
original benchmark's 3.4M/s measured raw `OrderBook::addOrder`. Different
layers, both real — stated so nobody thinks the numbers disagree.

## 5. Latency percentiles — single-threaded vs concurrent

Methodology (in the binary's header and output): single-operation timing
(never batch-amortized), 1,000-op warm-up discarded, 100,000 samples per
scenario, exact sorted-array percentiles, measured clock granularity 100 ns.

| INSERT, ns | p50 | p95 | p99 | p99.9 | max |
|---|--:|--:|--:|--:|--:|
| single-threaded (no lock) | 200 | 400 | 600 | 32,100 | 3,765,500 |
| locked, uncontended | 200 | 400 | 600 | 28,200 | 3,547,900 |
| locked, 3 contending writers | 300 | 600 | 17,800 | 499,900 | 9,031,800 |

| CANCEL, ns | p50 | p95 | p99 | p99.9 | max |
|---|--:|--:|--:|--:|--:|
| single-threaded (no lock) | 200 | 400 | 500 | 2,600 | 122,400 |
| locked, uncontended | 300 | 400 | 500 | 1,400 | 130,500 |
| locked, 3 contending writers | 400 | 600 | 9,300 | 558,300 | 24,922,300 |

| MATCH (10 fills/op), ns | p50 | p95 | p99 | p99.9 | max |
|---|--:|--:|--:|--:|--:|
| single-threaded (no lock) | 3,100 | 4,700 | 7,400 | 19,300 | 53,437,700 |
| locked, uncontended | 3,100 | 4,200 | 6,400 | 18,100 | 53,123,200 |
| locked, 3 contending writers | 4,600 | 7,400 | 155,400 | 759,400 | 6,203,900 |

Reading: the uncontended lock is invisible at the median (differences sit
below the 100 ns tick; cells where "locked" reads faster than "unlocked" are
noise, not magic). **Contention is a tail phenomenon** — p50 moves a few
hundred ns while p99/p99.9 blow out 25–500× because the measured thread
queues behind background exclusive holders. Max columns include OS scheduler
noise (general-purpose Windows, no core pinning, no IRQ isolation) — that is
the measurement environment, disclosed.

## 6. Races found and fixed during development

**Zero logic races found** — both gates passed on their first complete run,
normal and ASan builds. That is the payoff of the wrapper approach: the
single-threaded engine logic (already proven by the 12-test gate) executes
unmodified under one lock, so there was no hand-written interleaving code in
which a race could hide. One compile-time fix during development, not a
race: MSVC C3493 — lambdas with explicit capture lists can't implicitly use
non-static `constexpr` locals; fixed by making the test constants
`static constexpr`.

## 7. Regression check — original gate untouched

`correctness_test` after the session: **12/12 PASS, exit 0**, byte-identical
output to the pre-concurrency run including the stress line (9,136 trades,
214 resting, 1,146 cancels). No existing source file was modified
(`Types.hpp`, `OrderBook.*`, `MatchingEngine.*`, `MarketSimulator.*`,
`OrderFlowMetrics.*`, all tests/examples/benchmarks untouched except the
one-word §-renumber comment in `benchmark_main.cpp`).

## 8. Red flags

1. **Proof-strength gap, named:** no TSan on this toolchain. What exists:
   linearization-by-construction argument + 5/5 stress gate + ASan-clean.
   What's missing: a TSan pass. Until a Linux CI run exists, "race-free"
   should be claimed as "gate-verified, ASan-clean, correct by construction"
   — not as sanitizer-proven.
2. **`engineUnsynchronized()` is a loaded gun.** It exists so tests can do
   cheap post-join inspection; calling it while threads are live compiles
   fine and is a data race. Contract documented in the header; a production
   API would not ship it.
3. **`std::shared_mutex` fairness is implementation-defined.** Writer
   starvation under reader floods is possible in principle; on Windows
   (SRWLOCK) C3 showed healthy writer progress (5.8M writes vs 1.8M reads in
   5 s), but that's an observation about this platform, not a guarantee.
4. **Negative scaling is real:** 500k inserts/s at 16 threads vs 2.6M at 1.
   Anyone adopting this wrapper for a write-heavy multi-producer workload is
   using the wrong design — the README says so explicitly.
5. **`MatchResult` is returned by value**, so a large sweep copies its trade
   vector while holding the exclusive lock, lengthening the critical section.
   Harmless at this scale; would matter in production.

## 9. CEO decision points

**Ready to publish as the concurrency extension.** Every claim in README §8
is backed by output produced this session (normal + ASan runs); the
regression gate is untouched at 12/12; the one measurement that looks bad for
the design (negative 16-thread scaling) is printed in the README in its own
table, because that tradeoff being *understood* is the point of the piece.
One caveat to respect when talking about it: say "gate-verified + ASan-clean
+ correct by construction," not "TSan-verified" — until the Linux CI job runs.

## 10. Recommended next steps

1. **Linux CI (GitHub Actions):** gcc/clang matrix building all five targets,
   running both gates, plus a `-DLOB_ENABLE_TSAN=ON` job for the concurrent
   gate — closes the named proof gap and proves the code isn't MSVC-only.
2. If concurrent write throughput ever matters: **single-writer-per-instrument
   architecture** (one matching thread fed by an SPSC/MPSC queue) — the real
   exchange design, and a better next chapter than per-level locks.
3. Educational branch option: per-price-level locking with an explicit lock
   -ordering proof, benchmarked against this baseline — valuable precisely
   because the coarse version's numbers make the comparison honest.
4. Commit and push (user-initiated, per repo convention).
