// ============================================================================
// correctness_test.cpp — the 12-test correctness gate.
//
// Philosophy: tests with teeth, not decoration. Each test asserts a property
// listed in PROGRESS_REPORT.md §1.3 (written BEFORE these tests). The two
// classic order book implementation bugs get explicit tests:
//   * FOK partial-fill trap (test 4b: infeasible FOK must produce ZERO trades)
//   * stale empty price levels (test 9 + the integrity check in test 12)
//
// Prints PASS/FAIL per test and exits non-zero if any test fails.
// ============================================================================

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

#include "MatchingEngine.hpp"
#include "MarketSimulator.hpp"
#include "OrderBook.hpp"
#include "OrderFlowMetrics.hpp"

using namespace lob;

namespace {

int g_checkFailures = 0;
int g_testsFailed   = 0;
int g_testsRun      = 0;

#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::printf("       CHECK FAILED (line %d): %s\n", __LINE__, msg); \
            ++g_checkFailures;                                               \
        }                                                                    \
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

Order makeMarket(uint64_t id, uint64_t participant, Side side, uint64_t qty,
                 TimeInForce tif = TimeInForce::IOC) {
    Order o;
    o.orderId       = id;
    o.participantId = participant;
    o.side          = side;
    o.type          = OrderType::MARKET;
    o.price         = 0.0;
    o.quantity      = qty;
    o.tif           = tif;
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
// 1. PRICE-TIME PRIORITY — the single most important correctness property.
//    Three bids at the same price; a partial market sell must fill the
//    oldest fully, the second partially, and never touch the newest.
// ---------------------------------------------------------------------------
void test1_priceTimePriority() {
    MatchingEngine engine;
    engine.submitOrder(makeLimit(1, 101, Side::BID, 100.0, 10));  // T1 oldest
    engine.submitOrder(makeLimit(2, 102, Side::BID, 100.0, 10));  // T2
    engine.submitOrder(makeLimit(3, 103, Side::BID, 100.0, 10));  // T3 newest

    const MatchResult r = engine.submitOrder(makeMarket(4, 104, Side::ASK, 15));

    CHECK(r.trades.size() == 2, "expected exactly two trades");
    if (r.trades.size() == 2) {
        CHECK(r.trades[0].buyOrderId == 1, "oldest order (T1) must fill FIRST");
        CHECK(r.trades[0].quantity == 10, "T1 must fill its full 10");
        CHECK(r.trades[1].buyOrderId == 2, "second-oldest (T2) must fill SECOND");
        CHECK(r.trades[1].quantity == 5, "T2 must fill exactly 5");
        CHECK(std::fabs(r.trades[0].price - 100.0) < 1e-9, "trades at resting price");
    }
    CHECK(!engine.book().containsOrder(1), "T1 must be fully consumed");
    const auto t2 = engine.book().getOrder(2);
    CHECK(t2.has_value() && t2->filledQty == 5 && t2->remaining() == 5,
          "T2 must rest with 5 remaining");
    const auto t3 = engine.book().getOrder(3);
    CHECK(t3.has_value() && t3->filledQty == 0, "T3 (newest) must be UNTOUCHED");
    const BookSnapshot snap = engine.book().getSnapshot(1);
    CHECK(snap.bids.size() == 1 && snap.bids[0].totalQuantity == 15,
          "level must show 15 remaining across T2+T3");
}

// ---------------------------------------------------------------------------
// 2. SPREAD CALCULATION — bid 99.0, ask 101.0 => spread 2.0, mid 100.0.
// ---------------------------------------------------------------------------
void test2_spreadCalculation() {
    OrderBook book;
    CHECK(book.addOrder(makeLimit(1, 1, Side::BID, 99.0, 10)), "add bid");
    CHECK(book.addOrder(makeLimit(2, 2, Side::ASK, 101.0, 10)), "add ask");

    const auto spread = book.getSpread();
    CHECK(spread.has_value(), "spread must exist with both sides populated");
    if (spread) CHECK(std::fabs(*spread - 2.0) < 1e-9, "spread must equal 2.0");

    const BookSnapshot snap = book.getSnapshot(5);
    CHECK(std::fabs(snap.spread - 2.0) < 1e-9, "snapshot spread must equal 2.0");
    CHECK(std::fabs(snap.midPrice - 100.0) < 1e-9, "mid must equal 100.0");
    CHECK(!book.addOrder(makeLimit(1, 1, Side::BID, 98.0, 5)),
          "duplicate order id must be refused");
}

// ---------------------------------------------------------------------------
// 3. MARKET ORDER PARTIAL FILL — bigger than the book: fill what exists,
//    cancel the remainder (IOC), never rest.
// ---------------------------------------------------------------------------
void test3_marketPartialFill() {
    MatchingEngine engine;
    engine.submitOrder(makeLimit(1, 1, Side::ASK, 100.0, 10));

    const MatchResult r = engine.submitOrder(makeMarket(2, 2, Side::BID, 25));

    CHECK(!r.wasRejected, "market IOC must not be rejected");
    CHECK(r.trades.size() == 1, "one trade against the only resting order");
    CHECK(r.remainingOrder.filledQty == 10, "must fill the 10 that existed");
    CHECK(r.remainingOrder.remaining() == 15, "15 must remain unfilled");
    CHECK(r.remainingOrder.status == OrderStatus::CANCELLED,
          "remainder must be CANCELLED (IOC), not resting");
    CHECK(!engine.book().containsOrder(2), "market order must never rest");
    CHECK(!engine.book().getBestAsk().has_value(), "ask side must be empty");
}

// ---------------------------------------------------------------------------
// 4. FOK CORRECTNESS — both directions. 4b is the classic FOK bug: an
//    infeasible FOK must generate ZERO trades, not "some trades then cancel".
// ---------------------------------------------------------------------------
void test4_fokCorrectness() {
    {  // 4a: full quantity IS available -> full fill, no cancellation
        MatchingEngine engine;
        engine.submitOrder(makeLimit(1, 1, Side::ASK, 100.0, 10));
        engine.submitOrder(makeLimit(2, 2, Side::ASK, 101.0, 10));

        const MatchResult r =
            engine.submitOrder(makeLimit(3, 3, Side::BID, 101.0, 20, TimeInForce::FOK));

        CHECK(r.remainingOrder.status == OrderStatus::FILLED,
              "feasible FOK must fill completely");
        CHECK(r.remainingOrder.filledQty == 20, "all 20 must fill");
        CHECK(r.trades.size() == 2, "feasible FOK must produce two trades");
        CHECK(engine.book().openOrderCount() == 0, "book must be swept clean");
    }
    {  // 4b: full quantity NOT available -> zero fills, zero trades
        MatchingEngine engine;
        engine.submitOrder(makeLimit(1, 1, Side::ASK, 100.0, 10));
        const std::size_t tapeBefore = engine.tradeLog().size();

        const MatchResult r =
            engine.submitOrder(makeLimit(2, 2, Side::BID, 101.0, 20, TimeInForce::FOK));

        CHECK(r.trades.empty(), "infeasible FOK must generate ZERO trades");
        CHECK(engine.tradeLog().size() == tapeBefore,
              "no partial trades may reach the tape before the kill");
        CHECK(r.remainingOrder.status == OrderStatus::CANCELLED,
              "infeasible FOK must be cancelled in full");
        CHECK(r.remainingOrder.filledQty == 0, "zero fills before the kill");
        const auto resting = engine.book().getOrder(1);
        CHECK(resting.has_value() && resting->filledQty == 0 && resting->remaining() == 10,
              "resting ask must be completely untouched");
    }
}

// ---------------------------------------------------------------------------
// 5. CANCEL REMOVES FROM BOOK — a cancelled order can never trade.
// ---------------------------------------------------------------------------
void test5_cancelRemovesFromBook() {
    MatchingEngine engine;
    engine.submitOrder(makeLimit(1, 1, Side::BID, 100.0, 10));
    CHECK(engine.cancelOrder(1), "cancel of a resting order must succeed");
    CHECK(!engine.cancelOrder(1), "second cancel of the same id must fail");

    const MatchResult r = engine.submitOrder(makeLimit(2, 2, Side::ASK, 100.0, 10));
    CHECK(r.trades.empty(), "NO trade may occur against a cancelled order");
    CHECK(r.remainingOrder.status == OrderStatus::OPEN,
          "the would-be counterparty must simply rest");
    CHECK(!engine.book().getBestBid().has_value(), "bid side must be empty");
    CHECK(engine.book().getBestAsk().has_value(), "ask must now rest");
}

// ---------------------------------------------------------------------------
// 6. MODIFY REDUCES QUANTITY — reduce-only; an increase is rejected because
//    it would have to forfeit time priority (exchange rule).
// ---------------------------------------------------------------------------
void test6_modifyReducesQuantity() {
    MatchingEngine engine;
    engine.submitOrder(makeLimit(1, 1, Side::BID, 100.0, 100));

    CHECK(engine.modifyOrder(1, 50), "reduce 100 -> 50 must succeed");
    const auto o = engine.book().getOrder(1);
    CHECK(o.has_value() && o->remaining() == 50, "exactly 50 must remain");

    CHECK(!engine.modifyOrder(1, 150), "increase 50 -> 150 must be REJECTED");
    CHECK(!engine.modifyOrder(1, 50), "modify to the same quantity must be rejected");
    CHECK(!engine.modifyOrder(1, 0), "modify to zero must be rejected (use cancel)");
    CHECK(!engine.modifyOrder(999, 10), "modify of unknown id must be rejected");

    const BookSnapshot snap = engine.book().getSnapshot(1);
    CHECK(snap.bids.size() == 1 && snap.bids[0].totalQuantity == 50,
          "level aggregate must reflect the reduction");
}

// ---------------------------------------------------------------------------
// 7. SELF-TRADE PREVENTION — same participant on both sides: the aggressing
//    order is cancelled (cancel-newest policy), no trade, resting untouched.
// ---------------------------------------------------------------------------
void test7_selfTradePrevention() {
    MatchingEngine engine;
    engine.submitOrder(makeLimit(1, 7, Side::BID, 100.0, 10));  // participant 7
    const MatchResult r =
        engine.submitOrder(makeLimit(2, 7, Side::ASK, 100.0, 10));  // same firm

    CHECK(r.trades.empty(), "a participant must NEVER trade with itself");
    CHECK(r.remainingOrder.status == OrderStatus::CANCELLED,
          "the AGGRESSING order must be cancelled");
    CHECK(r.remainingOrder.filledQty == 0, "aggressor must have zero fills");
    const auto restingBid = engine.book().getOrder(1);
    CHECK(restingBid.has_value() && restingBid->remaining() == 10,
          "resting order must keep its full size and queue position");
    CHECK(!engine.book().containsOrder(2), "cancelled aggressor must not rest");
}

// ---------------------------------------------------------------------------
// 8. IOC IMMEDIATE CANCEL — no matching liquidity: cancel at once, never rest.
// ---------------------------------------------------------------------------
void test8_iocImmediateCancel() {
    MatchingEngine engine;
    const MatchResult r =
        engine.submitOrder(makeLimit(1, 1, Side::BID, 100.0, 10, TimeInForce::IOC));

    CHECK(r.trades.empty(), "IOC with an empty book must not trade");
    CHECK(r.remainingOrder.status == OrderStatus::CANCELLED,
          "IOC must be cancelled immediately");
    CHECK(engine.book().openOrderCount() == 0, "IOC must NEVER rest on the book");

    // MARKET+GTC is undefined and must be rejected with a clear reason.
    const MatchResult gtc =
        engine.submitOrder(makeMarket(2, 2, Side::BID, 10, TimeInForce::GTC));
    CHECK(gtc.wasRejected, "MARKET+GTC must be rejected");
    CHECK(!gtc.rejectReason.empty(), "rejection must carry a reason string");
}

// ---------------------------------------------------------------------------
// 9. PRICE LEVEL CLEANUP — a fully consumed level must vanish everywhere.
//    (The common bug: empty levels linger in the map and corrupt best-price.)
// ---------------------------------------------------------------------------
void test9_priceLevelCleanup() {
    MatchingEngine engine;
    engine.submitOrder(makeLimit(1, 1, Side::ASK, 100.0, 10));
    engine.submitOrder(makeLimit(2, 2, Side::ASK, 100.0, 5));

    const MatchResult r = engine.submitOrder(makeMarket(3, 3, Side::BID, 15));
    CHECK(r.remainingOrder.status == OrderStatus::FILLED, "must fill all 15");

    const BookSnapshot snap = engine.book().getSnapshot(10);
    CHECK(snap.asks.empty(), "emptied price level must vanish from the snapshot");
    CHECK(!engine.book().getBestAsk().has_value(), "best ask must be nullopt");
    CHECK(engine.book().levelCount(Side::ASK) == 0, "zero ask levels may remain");

    std::string why;
    CHECK(engine.book().validateIntegrity(&why),
          ("integrity after cleanup: " + why).c_str());
}

// ---------------------------------------------------------------------------
// 10. VWAP — must match a hand-calculated value exactly.
//     (10*100 + 20*101 + 30*102) / 60 = 6080/60 = 101.3333...
// ---------------------------------------------------------------------------
void test10_vwap() {
    std::vector<Trade> trades(3);
    trades[0].price = 100.0; trades[0].quantity = 10; trades[0].timestamp = 1;
    trades[1].price = 101.0; trades[1].quantity = 20; trades[1].timestamp = 2;
    trades[2].price = 102.0; trades[2].quantity = 30; trades[2].timestamp = 3;

    const double vwap = OrderFlowMetrics::computeVWAP(trades);
    CHECK(std::fabs(vwap - 6080.0 / 60.0) < 1e-9,
          "VWAP must equal hand-calculated 6080/60");

    CHECK(std::isnan(OrderFlowMetrics::computeVWAP({})), "empty tape => NaN");

    // TWAP sanity on the same tape over [1, 4]: price 100 holds 1 time unit,
    // 101 holds 1, 102 holds 1 => TWAP = (100+101+102)/3 = 101.
    const double twap = OrderFlowMetrics::computeTWAP(trades, 1, 4);
    CHECK(std::fabs(twap - 101.0) < 1e-9, "TWAP must equal hand-calculated 101");
}

// ---------------------------------------------------------------------------
// 11. ORDER FLOW IMBALANCE — known arrivals: bid volume 60, ask volume 40
//     => OFI = (60-40)/100 = +0.2 (buying pressure).
// ---------------------------------------------------------------------------
void test11_orderFlowImbalance() {
    std::vector<Order> arrivals;
    arrivals.push_back(makeLimit(1, 1, Side::BID, 100.0, 30));
    arrivals.push_back(makeLimit(2, 2, Side::BID, 99.9, 30));
    arrivals.push_back(makeLimit(3, 3, Side::ASK, 100.1, 40));
    arrivals[0].timestamp = 10;
    arrivals[1].timestamp = 20;
    arrivals[2].timestamp = 30;

    const double ofi = OrderFlowMetrics::computeOFI(arrivals, 0, 100);
    CHECK(ofi > 0.0, "net bid arrivals must give POSITIVE OFI (buying pressure)");
    CHECK(std::fabs(ofi - 0.2) < 1e-12, "OFI must equal (60-40)/100 = 0.2");

    // Window that excludes the ask arrival: OFI must become +1.0.
    const double ofiEarly = OrderFlowMetrics::computeOFI(arrivals, 0, 25);
    CHECK(std::fabs(ofiEarly - 1.0) < 1e-12, "bid-only window must give OFI = 1.0");

    CHECK(OrderFlowMetrics::computeOFI(arrivals, 500, 600) == 0.0,
          "empty window must give OFI = 0");
}

// ---------------------------------------------------------------------------
// 12. LARGE BOOK STRESS TEST — 10k inserts (many cross and trade), 5k random
//     cancels, 1k market orders; then a deep internal-consistency audit.
// ---------------------------------------------------------------------------
void test12_largeBookStress() {
    std::mt19937_64 rng(20260709ULL);
    MatchingEngine engine;
    std::uniform_int_distribution<int> priceStep(0, 200);  // 90.0..110.0, 0.10 grid
    std::uniform_int_distribution<uint64_t> qtyDist(1, 100);
    std::uniform_int_distribution<int> coin(0, 1);
    std::uniform_int_distribution<uint64_t> participantDist(1, 25);

    uint64_t nextId = 1;
    std::vector<uint64_t> submittedIds;
    int rejected = 0;

    for (int i = 0; i < 10000; ++i) {
        Order o;
        o.orderId       = nextId++;
        o.participantId = participantDist(rng);
        o.side          = coin(rng) ? Side::BID : Side::ASK;
        o.type          = OrderType::LIMIT;
        o.tif           = TimeInForce::GTC;
        o.price         = 90.0 + priceStep(rng) * 0.10;
        o.quantity      = qtyDist(rng);
        if (engine.submitOrder(o).wasRejected) ++rejected;
        submittedIds.push_back(o.orderId);
    }
    CHECK(rejected == 0, "no valid limit order may be rejected");

    // Audit at EVERY phase, so the deep checks run against a populated book
    // (an audit of an empty book passes trivially and proves nothing).
    std::string why;
    CHECK(engine.book().openOrderCount() > 0, "phase 1: book must be populated");
    CHECK(engine.book().validateIntegrity(&why),
          ("phase 1 (after inserts) integrity: " + why).c_str());

    std::shuffle(submittedIds.begin(), submittedIds.end(), rng);
    std::vector<uint64_t> cancelled;
    for (std::size_t i = 0; i < 5000; ++i) {
        // Some targets already filled — those cancels legitimately fail.
        if (engine.cancelOrder(submittedIds[i])) cancelled.push_back(submittedIds[i]);
    }

    CHECK(engine.book().validateIntegrity(&why),
          ("phase 2 (after cancels) integrity: " + why).c_str());

    for (int i = 0; i < 1000; ++i) {
        Order o;
        o.orderId       = nextId++;
        o.participantId = participantDist(rng);
        o.side          = coin(rng) ? Side::BID : Side::ASK;
        o.type          = OrderType::MARKET;
        o.tif           = TimeInForce::IOC;
        o.price         = 0.0;
        o.quantity      = qtyDist(rng);  // sized so the book SURVIVES the sweep
        engine.submitOrder(o);
    }

    CHECK(!engine.tradeLog().empty(), "trade count must be non-zero");
    CHECK(engine.book().openOrderCount() > 0,
          "final audit must run against a populated book, not a trivially "
          "consistent empty one");

    for (uint64_t id : cancelled) {
        if (engine.book().containsOrder(id)) {
            CHECK(false, "successfully cancelled order still resting (orphan)");
            break;
        }
    }

    // Deep audit: every resting order reachable at its correct price level,
    // aggregates exact, FIFO preserved, no empty levels, book uncrossed,
    // no orphaned index entries.
    const bool ok = engine.book().validateIntegrity(&why);
    CHECK(ok, ("phase 3 (final) integrity violated: " + why).c_str());

    bool orphanFound = false;
    for (uint64_t id : engine.book().openOrderIds()) {
        const auto o = engine.book().getOrder(id);
        if (!o.has_value() || o->remaining() == 0) { orphanFound = true; break; }
    }
    CHECK(!orphanFound, "every indexed id must resolve to a live resting order");

    std::printf("       (stress: %llu trades, %llu resting orders, %llu cancels ok)\n",
                static_cast<unsigned long long>(engine.tradeLog().size()),
                static_cast<unsigned long long>(engine.book().openOrderCount()),
                static_cast<unsigned long long>(cancelled.size()));
}

}  // namespace

int main() {
    std::printf("=========================================================\n");
    std::printf(" ORDER BOOK SIMULATOR — CORRECTNESS GATE (12 tests)\n");
    std::printf("=========================================================\n");

    runTest("1.  price-time priority (FIFO at equal price)", test1_priceTimePriority);
    runTest("2.  spread & mid calculation",                  test2_spreadCalculation);
    runTest("3.  market order partial fill (IOC remainder)", test3_marketPartialFill);
    runTest("4.  FOK atomicity (feasible + infeasible)",     test4_fokCorrectness);
    runTest("5.  cancel removes from book",                  test5_cancelRemovesFromBook);
    runTest("6.  modify is reduce-only",                     test6_modifyReducesQuantity);
    runTest("7.  self-trade prevention (cancel-newest)",     test7_selfTradePrevention);
    runTest("8.  IOC immediate cancel / MARKET+GTC reject",  test8_iocImmediateCancel);
    runTest("9.  price level cleanup",                       test9_priceLevelCleanup);
    runTest("10. VWAP vs hand calculation",                  test10_vwap);
    runTest("11. order flow imbalance sign & magnitude",     test11_orderFlowImbalance);
    runTest("12. large book stress + integrity audit",       test12_largeBookStress);

    std::printf("---------------------------------------------------------\n");
    if (g_testsFailed == 0) {
        std::printf(" GATE: PASS — %d/%d tests passed\n", g_testsRun, g_testsRun);
        return 0;
    }
    std::printf(" GATE: FAIL — %d of %d tests failed\n", g_testsFailed, g_testsRun);
    return 1;
}
