#pragma once
// ============================================================================
// Types.hpp — core value types for the limit order book simulator.
// Zero dependencies beyond the C++17 standard library.
//
// A NOTE ON PRICES AND FLOATING POINT
// -----------------------------------
// Prices here are `double` for readability. A production matching engine
// would use fixed-point integer arithmetic instead (e.g. price expressed as
// an integer number of ticks in an int64_t), because:
//
//   * Exact equality on doubles is unreliable. 100.10 has no exact binary
//     representation, so two prices that are "the same" economically can
//     differ in their last bits and land in DIFFERENT price levels — a
//     silent correctness failure, not a crash.
//   * Exchanges and regulators define ticks as exact decimal increments;
//     integer tick counts make every comparison, increment, and level key
//     exact by construction.
//
// Mitigations used in this simulator:
//   * every price COMPARISON in matching logic goes through the epsilon
//     helpers below (never raw ==, <, >), and
//   * all generated prices are snapped to a tick grid, so identical
//     economic prices produce bitwise-identical doubles for map keys.
// ============================================================================

#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

namespace lob {

// ---------------------------------------------------------------------------
// Epsilon-aware price comparison. ε is far below any realistic tick size
// (smallest common tick is 1e-4) and far above double noise at price ~1e4.
// ---------------------------------------------------------------------------
constexpr double kPriceEpsilon = 1e-9;

inline bool priceEq(double a, double b) { return std::fabs(a - b) < kPriceEpsilon; }
inline bool priceLt(double a, double b) { return a < b - kPriceEpsilon; }
inline bool priceGt(double a, double b) { return a > b + kPriceEpsilon; }
inline bool priceLe(double a, double b) { return !priceGt(a, b); }
inline bool priceGe(double a, double b) { return !priceLt(a, b); }

// ---------------------------------------------------------------------------
// Enums
// ---------------------------------------------------------------------------
enum class Side : uint8_t { BID, ASK };
enum class OrderType : uint8_t { LIMIT, MARKET, CANCEL };
enum class OrderStatus : uint8_t { OPEN, PARTIALLY_FILLED, FILLED, CANCELLED };
enum class TimeInForce : uint8_t { GTC, IOC, FOK };

inline const char* toString(Side s) { return s == Side::BID ? "BID" : "ASK"; }

inline const char* toString(OrderType t) {
    switch (t) {
        case OrderType::LIMIT:  return "LIMIT";
        case OrderType::MARKET: return "MARKET";
        case OrderType::CANCEL: return "CANCEL";
    }
    return "?";
}

inline const char* toString(OrderStatus s) {
    switch (s) {
        case OrderStatus::OPEN:             return "OPEN";
        case OrderStatus::PARTIALLY_FILLED: return "PARTIALLY_FILLED";
        case OrderStatus::FILLED:           return "FILLED";
        case OrderStatus::CANCELLED:        return "CANCELLED";
    }
    return "?";
}

inline const char* toString(TimeInForce t) {
    switch (t) {
        case TimeInForce::GTC: return "GTC";
        case TimeInForce::IOC: return "IOC";
        case TimeInForce::FOK: return "FOK";
    }
    return "?";
}

// ---------------------------------------------------------------------------
// Order
//
// participantId identifies the (hypothetical) trading firm that owns the
// order; it exists so the matching engine can do self-trade prevention.
// participantId == 0 means "anonymous": self-trade prevention is skipped.
// ---------------------------------------------------------------------------
struct Order {
    uint64_t    orderId       = 0;
    uint64_t    participantId = 0;
    uint64_t    timestamp     = 0;    // nanoseconds since epoch (simulated)
    Side        side          = Side::BID;
    OrderType   type          = OrderType::LIMIT;
    double      price         = 0.0;  // 0.0 for market orders
    uint64_t    quantity      = 0;
    uint64_t    filledQty     = 0;
    OrderStatus status        = OrderStatus::OPEN;
    TimeInForce tif           = TimeInForce::GTC;

    uint64_t remaining() const {
        return quantity > filledQty ? quantity - filledQty : 0;
    }
};

// ---------------------------------------------------------------------------
// Trade — one execution between exactly one buy order and one sell order.
// ---------------------------------------------------------------------------
struct Trade {
    uint64_t tradeId     = 0;
    uint64_t buyOrderId  = 0;
    uint64_t sellOrderId = 0;
    double   price       = 0.0;
    uint64_t quantity    = 0;
    uint64_t timestamp   = 0;
};

// ---------------------------------------------------------------------------
// PriceLevel / BookSnapshot — read-only views for display and metrics.
// spread/midPrice are NaN when either side of the book is empty.
// ---------------------------------------------------------------------------
struct PriceLevel {
    double   price         = 0.0;
    uint64_t totalQuantity = 0;
    uint64_t orderCount    = 0;
};

struct BookSnapshot {
    std::vector<PriceLevel> bids;  // sorted descending (best bid first)
    std::vector<PriceLevel> asks;  // sorted ascending  (best ask first)
    double spread   = std::numeric_limits<double>::quiet_NaN();
    double midPrice = std::numeric_limits<double>::quiet_NaN();
};

}  // namespace lob
