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
   follow-up commit that shows production awareness (README §9).
