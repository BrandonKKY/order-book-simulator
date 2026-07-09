#pragma once
// ============================================================================
// OrderFlowMetrics.hpp — microstructure signals computed from order/trade flow.
//
// All functions are pure (no state) and return NaN when the input is empty
// or otherwise undefined, so callers can distinguish "no data" from 0.
// ============================================================================

#include <cstdint>
#include <vector>

#include "Types.hpp"

namespace lob {

class OrderFlowMetrics {
public:
    // Order Flow Imbalance over [windowStart, windowEnd] (inclusive):
    //
    //     OFI = (bid volume arriving - ask volume arriving) / total volume
    //
    // > 0 indicates buying pressure, < 0 selling pressure, 0 balance (or no
    // arrivals). CANCEL requests are excluded; LIMIT and MARKET arrivals count.
    //
    // Reference: R. Cont, A. Kukanov, S. Stoikov (2014), "The Price Impact of
    // Order Book Events", Journal of Financial Econometrics 12(1), 47-88.
    // Note: this is the simplified volume-arrival form of their signal; the
    // paper's OFI is built from size changes at the best bid/ask quotes. The
    // simplification keeps the sign semantics (net arriving buy pressure)
    // without requiring quote-by-quote book reconstruction.
    static double computeOFI(const std::vector<Order>& orders,
                             uint64_t windowStart, uint64_t windowEnd);

    // Volume-weighted average price: sum(price*qty) / sum(qty). NaN if empty.
    static double computeVWAP(const std::vector<Trade>& trades);

    // Time-weighted average price over [startTime, endTime]. Each trade's
    // price is weighted by how long it stood as the last traded price
    // (until the next trade, or endTime for the final one). Falls back to
    // the arithmetic mean if all trades share one timestamp. NaN if no
    // trades fall inside the window.
    static double computeTWAP(const std::vector<Trade>& trades,
                              uint64_t startTime, uint64_t endTime);

    // Bid-ask spread per snapshot, in order. NaN entries where either side
    // of the book was empty.
    static std::vector<double> computeSpreadHistory(
        const std::vector<BookSnapshot>& snapshots);

    // Price impact of a single order:
    //
    //     (VWAP of the trades caused by the order - pre-order mid) / pre-order mid
    //
    // `trades` may be the full tape; only trades where this order was the
    // buyer or seller are counted. Positive for a buy that pushed the price
    // up, negative for a sell that pushed it down. NaN if the order traded
    // nothing or preOrderMidPrice is not positive.
    static double computeMarketImpact(const Order& order,
                                      const std::vector<Trade>& trades,
                                      double preOrderMidPrice);
};

}  // namespace lob
