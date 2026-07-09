// ============================================================================
// examples/main.cpp — runnable demo for the fictional instrument "AAPL_SIM".
//
// Submits a realistic sequence (5 limit orders per side, 2 market orders,
// 1 cancel, 1 modify), printing the book ladder after every operation, then
// prints the full trade tape and closing metrics (spread, VWAP, OFI), and
// finishes with a short seeded MarketSimulator run.
//
// Pure simulation — no broker, no live market, no network.
// ============================================================================

#include <algorithm>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <vector>

#include "MarketSimulator.hpp"
#include "MatchingEngine.hpp"
#include "OrderFlowMetrics.hpp"

using namespace lob;

namespace {

void printBook(const OrderBook& book) {
    const BookSnapshot snap = book.getSnapshot(5);
    std::printf("      %10s %9s | %-9s %-10s\n", "bid qty", "bid px", "ask px",
                "ask qty");
    const std::size_t rows = std::max(snap.bids.size(), snap.asks.size());
    if (rows == 0) std::printf("      %10s\n", "(empty)");
    for (std::size_t i = 0; i < rows; ++i) {
        char bidQty[24] = "", bidPx[24] = "", askPx[24] = "", askQty[24] = "";
        if (i < snap.bids.size()) {
            std::snprintf(bidQty, sizeof bidQty, "%llu",
                          static_cast<unsigned long long>(snap.bids[i].totalQuantity));
            std::snprintf(bidPx, sizeof bidPx, "%.2f", snap.bids[i].price);
        }
        if (i < snap.asks.size()) {
            std::snprintf(askPx, sizeof askPx, "%.2f", snap.asks[i].price);
            std::snprintf(askQty, sizeof askQty, "%llu",
                          static_cast<unsigned long long>(snap.asks[i].totalQuantity));
        }
        std::printf("      %10s %9s | %-9s %-10s\n", bidQty, bidPx, askPx, askQty);
    }
    if (!std::isnan(snap.spread)) {
        std::printf("      spread: %.2f   mid: %.3f\n", snap.spread, snap.midPrice);
    }
    std::printf("\n");
}

Order limitOrder(uint64_t id, uint64_t participant, Side side, double price,
                 uint64_t qty) {
    Order o;
    o.orderId       = id;
    o.participantId = participant;
    o.side          = side;
    o.type          = OrderType::LIMIT;
    o.price         = price;
    o.quantity      = qty;
    o.tif           = TimeInForce::GTC;
    return o;
}

Order marketOrder(uint64_t id, uint64_t participant, Side side, uint64_t qty) {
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

void submitAndReport(MatchingEngine& engine, std::vector<Order>& arrivals,
                     const Order& order, const char* description) {
    std::printf("  >> %s\n", description);
    arrivals.push_back(order);
    const MatchResult result = engine.submitOrder(order);
    if (result.wasRejected) {
        std::printf("     REJECTED: %s\n", result.rejectReason.c_str());
    }
    for (const Trade& t : result.trades) {
        std::printf("     TRADE #%llu: %llu @ %.2f  (buy id %llu / sell id %llu)\n",
                    static_cast<unsigned long long>(t.tradeId),
                    static_cast<unsigned long long>(t.quantity), t.price,
                    static_cast<unsigned long long>(t.buyOrderId),
                    static_cast<unsigned long long>(t.sellOrderId));
    }
    std::printf("     order %llu -> %s (filled %llu of %llu)\n",
                static_cast<unsigned long long>(result.remainingOrder.orderId),
                toString(result.remainingOrder.status),
                static_cast<unsigned long long>(result.remainingOrder.filledQty),
                static_cast<unsigned long long>(result.remainingOrder.quantity));
    printBook(engine.book());
}

}  // namespace

int main() {
    std::printf("=================================================================\n");
    std::printf(" ORDER BOOK SIMULATOR — demo, instrument: AAPL_SIM (fictional)\n");
    std::printf(" pure simulation: no broker, no live market data\n");
    std::printf("=================================================================\n\n");

    MatchingEngine engine;
    std::vector<Order> arrivals;  // every submitted order, for the OFI metric

    std::printf("  initial book (empty):\n");
    printBook(engine.book());

    // ---- 5 limit bids -----------------------------------------------------
    submitAndReport(engine, arrivals, limitOrder(1, 11, Side::BID, 99.95, 100),
                    "LIMIT BID  100 @ 99.95  (id 1, firm 11)");
    submitAndReport(engine, arrivals, limitOrder(2, 12, Side::BID, 99.90, 200),
                    "LIMIT BID  200 @ 99.90  (id 2, firm 12)");
    submitAndReport(engine, arrivals, limitOrder(3, 13, Side::BID, 99.85, 150),
                    "LIMIT BID  150 @ 99.85  (id 3, firm 13)");
    submitAndReport(engine, arrivals, limitOrder(4, 14, Side::BID, 99.80, 100),
                    "LIMIT BID  100 @ 99.80  (id 4, firm 14)");
    submitAndReport(engine, arrivals, limitOrder(5, 15, Side::BID, 99.75, 250),
                    "LIMIT BID  250 @ 99.75  (id 5, firm 15)");

    // ---- 5 limit asks -------------------------------------------------------
    submitAndReport(engine, arrivals, limitOrder(6, 21, Side::ASK, 100.05, 120),
                    "LIMIT ASK  120 @ 100.05 (id 6, firm 21)");
    submitAndReport(engine, arrivals, limitOrder(7, 22, Side::ASK, 100.10, 180),
                    "LIMIT ASK  180 @ 100.10 (id 7, firm 22)");
    submitAndReport(engine, arrivals, limitOrder(8, 23, Side::ASK, 100.15, 90),
                    "LIMIT ASK   90 @ 100.15 (id 8, firm 23)");
    submitAndReport(engine, arrivals, limitOrder(9, 24, Side::ASK, 100.20, 200),
                    "LIMIT ASK  200 @ 100.20 (id 9, firm 24)");
    submitAndReport(engine, arrivals, limitOrder(10, 25, Side::ASK, 100.25, 150),
                    "LIMIT ASK  150 @ 100.25 (id 10, firm 25)");

    // ---- 2 market orders ----------------------------------------------------
    submitAndReport(engine, arrivals, marketOrder(11, 31, Side::BID, 250),
                    "MARKET BUY  250 (id 11, firm 31, IOC) — sweeps the ask side");
    submitAndReport(engine, arrivals, marketOrder(12, 32, Side::ASK, 300),
                    "MARKET SELL 300 (id 12, firm 32, IOC) — sweeps the bid side");

    // ---- 1 cancel -----------------------------------------------------------
    std::printf("  >> CANCEL id 3 (the 150 @ 99.85 bid)\n");
    std::printf("     cancel %s\n", engine.cancelOrder(3) ? "OK" : "FAILED");
    printBook(engine.book());

    // ---- 1 modify (reduce-only) ----------------------------------------------
    std::printf("  >> MODIFY id 9: open quantity 200 -> 100 (reduce keeps queue slot)\n");
    std::printf("     modify %s\n", engine.modifyOrder(9, 100) ? "OK" : "FAILED");
    printBook(engine.book());

    // ---- trade tape + closing metrics ----------------------------------------
    std::printf("  ---- full trade tape ----\n");
    for (const Trade& t : engine.tradeLog()) {
        std::printf("     #%llu: %llu @ %.2f  (buy id %llu / sell id %llu)\n",
                    static_cast<unsigned long long>(t.tradeId),
                    static_cast<unsigned long long>(t.quantity), t.price,
                    static_cast<unsigned long long>(t.buyOrderId),
                    static_cast<unsigned long long>(t.sellOrderId));
    }

    const auto spread = engine.book().getSpread();
    const double vwap = OrderFlowMetrics::computeVWAP(engine.tradeLog());
    const double ofi  = OrderFlowMetrics::computeOFI(
        arrivals, 0, ~static_cast<uint64_t>(0));

    std::printf("\n  ---- closing metrics ----\n");
    if (spread) std::printf("     final spread : %.2f\n", *spread);
    else        std::printf("     final spread : n/a (one-sided book)\n");
    std::printf("     session VWAP : %.4f\n", vwap);
    std::printf("     session OFI  : %+.4f  (%s)\n", ofi,
                ofi > 0 ? "net buying pressure"
                        : (ofi < 0 ? "net selling pressure" : "balanced"));

    // ---- bonus: a short seeded simulator run -----------------------------------
    std::printf("\n=================================================================\n");
    std::printf(" MarketSimulator: 2,000 seeded random operations (test harness,\n");
    std::printf(" not a microstructure model) — initial 100.00, tick 0.01, seed 42\n");
    std::printf("=================================================================\n");
    MarketSimulator sim(100.0, 0.01, 2.0, 42);
    const SimulationResult res = sim.runScenario(2000);
    std::printf("   orders submitted : %llu (%llu limit / %llu market / %llu cancels, %llu ok)\n",
                static_cast<unsigned long long>(res.ordersSubmitted),
                static_cast<unsigned long long>(res.limitOrders),
                static_cast<unsigned long long>(res.marketOrders),
                static_cast<unsigned long long>(res.cancelsAttempted),
                static_cast<unsigned long long>(res.cancelsSucceeded));
    std::printf("   trades / volume  : %llu / %llu\n",
                static_cast<unsigned long long>(res.totalTrades),
                static_cast<unsigned long long>(res.totalVolume));
    std::printf("   VWAP             : %.4f\n", res.vwap);
    if (!std::isnan(res.finalSpread))
        std::printf("   final spread     : %.4f\n", res.finalSpread);
    std::printf("   final depth      : %llu bid levels / %llu ask levels (%llu resting orders)\n",
                static_cast<unsigned long long>(res.finalBidLevels),
                static_cast<unsigned long long>(res.finalAskLevels),
                static_cast<unsigned long long>(res.restingOrders));

    std::string why;
    std::printf("   integrity check  : %s\n",
                sim.engine().book().validateIntegrity(&why) ? "OK" : why.c_str());
    return 0;
}
