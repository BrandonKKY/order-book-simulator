#include "MarketSimulator.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace lob {

MarketSimulator::MarketSimulator(double initialPrice, double tickSize,
                                 double spreadMultiple, uint64_t seed)
    : rng_(seed),
      initialPrice_(initialPrice),
      tickSize_(tickSize),
      spreadMultiple_(spreadMultiple < 1.0 ? 1.0 : spreadMultiple),
      simTimeNs_(1'000'000'000ULL) {}  // simulation starts at t = 1s

uint64_t MarketSimulator::advanceTime() {
    std::uniform_int_distribution<uint64_t> gapNs(1'000, 1'000'000);  // 1us..1ms
    simTimeNs_ += gapNs(rng_);
    return simTimeNs_;
}

double MarketSimulator::currentMid() const {
    const auto bid = engine_.book().getBestBid();
    const auto ask = engine_.book().getBestAsk();
    if (bid && ask) return (*bid + *ask) / 2.0;
    if (bid) return *bid;
    if (ask) return *ask;
    return initialPrice_;
}

double MarketSimulator::roundToTick(double price) const {
    // Snapping to the tick grid guarantees that equal economic prices are
    // bitwise-identical doubles, so map keys collide correctly.
    double ticks = std::round(price / tickSize_);
    if (ticks < 1.0) ticks = 1.0;  // never at or below zero
    return ticks * tickSize_;
}

Order MarketSimulator::generateLimitOrder() {
    std::uniform_int_distribution<int> sideDist(0, 1);
    std::uniform_int_distribution<int> offsetTicks(
        -2, static_cast<int>(std::lround(10.0 * spreadMultiple_)));
    std::uniform_int_distribution<uint64_t> qtyDist(1, 200);
    std::uniform_int_distribution<uint64_t> participantDist(1, 50);

    Order order;
    order.orderId       = nextOrderId_++;
    order.participantId = participantDist(rng_);
    order.timestamp     = advanceTime();
    order.side          = (sideDist(rng_) == 0) ? Side::BID : Side::ASK;
    order.type          = OrderType::LIMIT;
    order.tif           = TimeInForce::GTC;
    order.quantity      = qtyDist(rng_);

    const double mid    = currentMid();
    const int    offset = offsetTicks(rng_);  // negative => crosses the touch
    const double raw    = (order.side == Side::BID) ? mid - offset * tickSize_
                                                    : mid + offset * tickSize_;
    order.price = roundToTick(raw);
    return order;
}

Order MarketSimulator::generateMarketOrder() {
    std::uniform_int_distribution<int> sideDist(0, 1);
    std::uniform_int_distribution<uint64_t> qtyDist(1, 400);
    std::uniform_int_distribution<uint64_t> participantDist(1, 50);

    Order order;
    order.orderId       = nextOrderId_++;
    order.participantId = participantDist(rng_);
    order.timestamp     = advanceTime();
    order.side          = (sideDist(rng_) == 0) ? Side::BID : Side::ASK;
    order.type          = OrderType::MARKET;
    order.tif           = TimeInForce::IOC;  // never rests; MARKET+GTC is rejected
    order.price         = 0.0;
    order.quantity      = qtyDist(rng_);
    return order;
}

uint64_t MarketSimulator::generateCancelRequest() {
    if (restingIds_.empty()) return 0;
    std::uniform_int_distribution<std::size_t> pick(0, restingIds_.size() - 1);
    return restingIds_[pick(rng_)];
}

void MarketSimulator::absorbTrades(const MatchResult& result,
                                   SimulationResult& tally,
                                   double& vwapNumerator) {
    for (const Trade& t : result.trades) {
        ++tally.totalTrades;
        tally.totalVolume += t.quantity;
        vwapNumerator += t.price * static_cast<double>(t.quantity);
    }
}

SimulationResult MarketSimulator::runScenario(int numOrders) {
    SimulationResult result;
    double vwapNumerator = 0.0;
    std::uniform_real_distribution<double> mix(0.0, 1.0);

    for (int i = 0; i < numOrders; ++i) {
        const double roll = mix(rng_);

        if (roll < 0.15 && !restingIds_.empty()) {
            const uint64_t id = generateCancelRequest();
            ++result.cancelsAttempted;
            if (engine_.cancelOrder(id)) ++result.cancelsSucceeded;
            // Drop the id either way: if the cancel failed the order already
            // filled, so it is stale as a future candidate too.
            restingIds_.erase(std::remove(restingIds_.begin(), restingIds_.end(), id),
                              restingIds_.end());
        } else if (roll < 0.30) {
            ++result.marketOrders;
            absorbTrades(engine_.submitOrder(generateMarketOrder()), result,
                         vwapNumerator);
        } else {
            ++result.limitOrders;
            const Order order = generateLimitOrder();
            const MatchResult r = engine_.submitOrder(order);
            absorbTrades(r, result, vwapNumerator);
            if (r.remainingOrder.status == OrderStatus::OPEN ||
                r.remainingOrder.status == OrderStatus::PARTIALLY_FILLED) {
                restingIds_.push_back(order.orderId);
            }
        }
    }

    result.ordersSubmitted = static_cast<uint64_t>(numOrders);
    result.vwap = (result.totalVolume > 0)
                      ? vwapNumerator / static_cast<double>(result.totalVolume)
                      : std::numeric_limits<double>::quiet_NaN();
    const auto spread = engine_.book().getSpread();
    result.finalSpread = spread ? *spread
                                : std::numeric_limits<double>::quiet_NaN();
    result.finalBidLevels = engine_.book().levelCount(Side::BID);
    result.finalAskLevels = engine_.book().levelCount(Side::ASK);
    result.restingOrders  = engine_.book().openOrderCount();
    return result;
}

}  // namespace lob
