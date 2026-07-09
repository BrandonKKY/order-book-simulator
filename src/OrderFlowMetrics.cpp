#include "OrderFlowMetrics.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace lob {

namespace {
constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
}

double OrderFlowMetrics::computeOFI(const std::vector<Order>& orders,
                                    uint64_t windowStart, uint64_t windowEnd) {
    double bidVolume = 0.0;
    double askVolume = 0.0;
    for (const Order& o : orders) {
        if (o.timestamp < windowStart || o.timestamp > windowEnd) continue;
        if (o.type == OrderType::CANCEL) continue;
        if (o.side == Side::BID) bidVolume += static_cast<double>(o.quantity);
        else                     askVolume += static_cast<double>(o.quantity);
    }
    const double total = bidVolume + askVolume;
    if (total <= 0.0) return 0.0;
    return (bidVolume - askVolume) / total;
}

double OrderFlowMetrics::computeVWAP(const std::vector<Trade>& trades) {
    double sumPQ = 0.0;
    double sumQ  = 0.0;
    for (const Trade& t : trades) {
        sumPQ += t.price * static_cast<double>(t.quantity);
        sumQ  += static_cast<double>(t.quantity);
    }
    if (sumQ <= 0.0) return kNaN;
    return sumPQ / sumQ;
}

double OrderFlowMetrics::computeTWAP(const std::vector<Trade>& trades,
                                     uint64_t startTime, uint64_t endTime) {
    std::vector<Trade> window;
    window.reserve(trades.size());
    for (const Trade& t : trades) {
        if (t.timestamp >= startTime && t.timestamp <= endTime) window.push_back(t);
    }
    if (window.empty()) return kNaN;

    std::sort(window.begin(), window.end(),
              [](const Trade& a, const Trade& b) { return a.timestamp < b.timestamp; });

    if (window.size() == 1) return window.front().price;

    double weighted = 0.0;
    uint64_t totalDuration = 0;
    for (std::size_t i = 0; i < window.size(); ++i) {
        const uint64_t next =
            (i + 1 < window.size()) ? window[i + 1].timestamp : endTime;
        const uint64_t duration =
            (next > window[i].timestamp) ? next - window[i].timestamp : 0;
        weighted += window[i].price * static_cast<double>(duration);
        totalDuration += duration;
    }
    if (totalDuration == 0) {  // all trades at one instant
        double sum = 0.0;
        for (const Trade& t : window) sum += t.price;
        return sum / static_cast<double>(window.size());
    }
    return weighted / static_cast<double>(totalDuration);
}

std::vector<double> OrderFlowMetrics::computeSpreadHistory(
    const std::vector<BookSnapshot>& snapshots) {
    std::vector<double> spreads;
    spreads.reserve(snapshots.size());
    for (const BookSnapshot& snap : snapshots) spreads.push_back(snap.spread);
    return spreads;
}

double OrderFlowMetrics::computeMarketImpact(const Order& order,
                                             const std::vector<Trade>& trades,
                                             double preOrderMidPrice) {
    if (!(preOrderMidPrice > 0.0) || !std::isfinite(preOrderMidPrice)) return kNaN;

    std::vector<Trade> caused;
    for (const Trade& t : trades) {
        if (t.buyOrderId == order.orderId || t.sellOrderId == order.orderId) {
            caused.push_back(t);
        }
    }
    const double vwap = computeVWAP(caused);
    if (std::isnan(vwap)) return kNaN;
    return (vwap - preOrderMidPrice) / preOrderMidPrice;
}

}  // namespace lob
