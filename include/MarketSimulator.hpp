#pragma once
// ============================================================================
// MarketSimulator.hpp — a seeded, configurable order-flow generator.
//
// IMPORTANT: this is NOT a model of real market microstructure. Real order
// flow is autocorrelated, clustered in time, and strategic; this generator
// draws independent uniform prices/sizes around the current mid. Its only
// job is to be a reproducible TEST HARNESS that exercises the book and the
// matching engine with a realistic MIX of operations (limit orders that
// sometimes cross, market orders, cancels) so that the correctness tests
// and benchmarks have deterministic traffic to chew on.
//
// Reproducibility: fully determined by the seed for a given compiler /
// standard library (C++ <random> distributions are not specified bit-exactly
// across implementations, so cross-toolchain runs may differ).
// ============================================================================

#include <cstdint>
#include <random>
#include <vector>

#include "MatchingEngine.hpp"
#include "Types.hpp"

namespace lob {

struct SimulationResult {
    uint64_t ordersSubmitted  = 0;
    uint64_t limitOrders      = 0;
    uint64_t marketOrders     = 0;
    uint64_t cancelsAttempted = 0;
    uint64_t cancelsSucceeded = 0;
    uint64_t totalTrades      = 0;
    uint64_t totalVolume      = 0;
    double   vwap             = 0.0;  // NaN if no trades
    double   finalSpread      = 0.0;  // NaN if either side empty at the end
    std::size_t finalBidLevels  = 0;
    std::size_t finalAskLevels  = 0;
    std::size_t restingOrders   = 0;
};

class MarketSimulator {
public:
    // initialPrice   — mid used before the book has two sides
    // tickSize       — all generated prices are snapped to this grid
    // spreadMultiple — width of the limit-price band around mid, in units of
    //                  10 ticks (1.0 => up to 10 ticks away, 2.0 => up to 20)
    // seed           — RNG seed; same seed => same scenario on one toolchain
    MarketSimulator(double initialPrice, double tickSize,
                    double spreadMultiple, uint64_t seed);

    // A GTC limit order near the current mid. Offsets from -2 ticks
    // (aggressive: crosses the touch and trades on arrival) up to
    // +10*spreadMultiple ticks (passive: rests in the book).
    Order generateLimitOrder();

    // An IOC market order with random side and size.
    Order generateMarketOrder();

    // A candidate order id to cancel, drawn uniformly from orders this
    // simulator has seen rest on the book. Returns 0 if none are known.
    // The candidate may have filled since it rested — a cancel that then
    // fails is normal traffic, exactly like a real venue.
    uint64_t generateCancelRequest();

    // Submit `numOrders` operations: ~70% limit, ~15% market, ~15% cancel
    // (cancel slots fall through to limit orders while nothing is resting).
    SimulationResult runScenario(int numOrders);

    const MatchingEngine& engine() const { return engine_; }
    MatchingEngine& engine() { return engine_; }

private:
    double   currentMid() const;
    double   roundToTick(double price) const;
    uint64_t advanceTime();
    void     absorbTrades(const MatchResult& result, SimulationResult& tally,
                          double& vwapNumerator);

    MatchingEngine engine_;
    std::mt19937_64 rng_;
    double initialPrice_;
    double tickSize_;
    double spreadMultiple_;
    uint64_t nextOrderId_ = 1;
    uint64_t simTimeNs_;
    std::vector<uint64_t> restingIds_;
};

}  // namespace lob
