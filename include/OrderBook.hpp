#pragma once
// ============================================================================
// OrderBook.hpp — the core price-time priority book structure.
//
// DATA STRUCTURE DECISION (see also PROGRESS_REPORT.md §1.1, written before
// this code):
//
//   bids_ : std::map<double, Level, std::greater<double>>  (best bid = begin())
//   asks_ : std::map<double, Level, std::less<double>>     (best ask = begin())
//
//   std::map over std::unordered_map for price levels because every hot READ
//   path needs ordered iteration by price: matching walks levels best-first,
//   snapshots want the top-N levels sorted, and the spread needs the two
//   begin() keys. A hash map would force collect-and-sort (O(L log L)) on
//   every one of those reads, making it strictly worse despite O(1) lookup.
//   With std::map, best price is O(1), level insert/erase is O(log L), and
//   L (distinct price levels) is small in practice.
//
//   Level.orders : std::list<Order> — FIFO queue with two properties
//   std::queue cannot provide: O(1) erase in the middle (cancel) and
//   iterator stability (required so the ID index below stays valid while
//   neighbors are inserted/erased). Arrival order = list order = time
//   priority; the front of the list is always the oldest live order.
//
//   index_ : std::unordered_map<orderId, Locator{side, price, list iterator}>
//   gives O(1) average cancel/modify lookup; the stored price makes empty
//   level cleanup O(log L).
//
//   Level.totalQty caches the sum of resting quantity at the level so
//   snapshots cost O(depth). validateIntegrity() cross-checks the cache
//   against the true sum — cached aggregates that silently drift are a
//   classic order book bug.
// ============================================================================

#include <cstdint>
#include <list>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "Types.hpp"

namespace lob {

class OrderBook {
public:
    // Result of filling against the front (oldest, best-priced) resting
    // order: how much traded and a post-fill copy of the resting order.
    struct FillResult {
        uint64_t qty = 0;
        Order    resting{};
    };

    // ---- write API -------------------------------------------------------
    // Adds a resting limit order. Returns false if the orderId already
    // exists, the order is not a LIMIT, has no open quantity, or has a
    // non-positive price. O(log L) level lookup + O(1) FIFO append.
    bool addOrder(const Order& order);

    // Removes a resting order. Returns false if the id is unknown (never
    // existed, already filled, or already cancelled). O(1) average lookup,
    // O(log L) when the level becomes empty and must be erased.
    bool cancelOrder(uint64_t orderId);

    // Reduce-only modify: sets the order's OPEN quantity to newQty, keeping
    // its place in the queue. Returns false if the order is unknown, or
    // newQty is zero or >= the current open quantity.
    //
    // Why reduce-only? On real exchanges, increasing an order's size is
    // treated as a cancel/replace: the larger order goes to the BACK of the
    // time-priority queue, because letting it keep its old slot would let a
    // participant "reserve" queue position with a tiny order and inflate it
    // later — unfair to everyone queued behind. Reducing size takes nothing
    // from anyone behind you, so priority is kept.
    bool modifyOrder(uint64_t orderId, uint64_t newQty);

    // ---- read API ----------------------------------------------------------
    BookSnapshot getSnapshot(int depth) const;
    std::optional<double> getBestBid() const;
    std::optional<double> getBestAsk() const;
    std::optional<double> getSpread() const;
    std::optional<double> getMidPrice() const;

    // ---- matching-engine interface ----------------------------------------
    // Oldest order at the best price on `restingSide` (nullptr if that side
    // is empty). The engine inspects it for price crossing and self-trade
    // prevention before committing to a fill.
    const Order* frontOrder(Side restingSide) const;

    // Fill up to maxQty against that front order. Applies the fill, pops the
    // order if fully filled, and erases the price level if it empties
    // (price-level cleanup). Returns the filled quantity and a post-fill
    // copy of the resting order for trade construction.
    FillResult fillFront(Side restingSide, uint64_t maxQty);

    // Liquidity reachable by `aggressor` without mutating the book — used by
    // the FOK feasibility pre-check. Walks the opposite side best-first,
    // stops at the aggressor's limit price (for limit orders) and at the
    // first same-participant order (self-trade prevention would cancel the
    // aggressor there, so liquidity behind it is unreachable). Capped at
    // aggressor.remaining().
    uint64_t quantityAvailableFor(const Order& aggressor) const;

    // ---- introspection (tests, metrics, tooling) ---------------------------
    bool containsOrder(uint64_t orderId) const;
    std::optional<Order> getOrder(uint64_t orderId) const;
    std::size_t openOrderCount() const;
    std::size_t levelCount(Side side) const;
    std::vector<uint64_t> openOrderIds() const;

    // Deep consistency check used by the stress test: no empty levels,
    // cached level quantities equal true sums, every resting order indexed
    // and every index entry live, FIFO timestamps non-decreasing within a
    // level, and the book never crossed (best bid < best ask). Returns false
    // and a reason on the first violation.
    bool validateIntegrity(std::string* error = nullptr) const;

private:
    struct Level {
        std::list<Order> orders;      // FIFO: front = oldest
        uint64_t         totalQty = 0;
    };

    using BidMap = std::map<double, Level, std::greater<double>>;
    using AskMap = std::map<double, Level, std::less<double>>;

    struct Locator {
        Side   side;
        double price;
        std::list<Order>::iterator it;
    };

    template <typename MapT>
    bool addToSide(MapT& sideMap, const Order& order);

    template <typename MapT>
    void removeFromSide(MapT& sideMap, const Locator& loc);

    template <typename MapT>
    FillResult fillFrontOn(MapT& sideMap, uint64_t maxQty);

    BidMap bids_;
    AskMap asks_;
    std::unordered_map<uint64_t, Locator> index_;
};

}  // namespace lob
