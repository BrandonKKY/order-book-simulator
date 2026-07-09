#include "OrderBook.hpp"

#include <algorithm>
#include <cmath>

namespace lob {

// ---------------------------------------------------------------------------
// write API
// ---------------------------------------------------------------------------

bool OrderBook::addOrder(const Order& order) {
    if (order.type != OrderType::LIMIT) return false;
    if (order.remaining() == 0) return false;
    if (!(order.price > 0.0) || !std::isfinite(order.price)) return false;
    if (index_.find(order.orderId) != index_.end()) return false;

    if (order.side == Side::BID) return addToSide(bids_, order);
    return addToSide(asks_, order);
}

template <typename MapT>
bool OrderBook::addToSide(MapT& sideMap, const Order& order) {
    Level& level = sideMap[order.price];   // O(log L) find-or-create
    level.orders.push_back(order);         // O(1) append = time priority
    level.totalQty += order.remaining();
    index_.emplace(order.orderId,
                   Locator{order.side, order.price, std::prev(level.orders.end())});
    return true;
}

bool OrderBook::cancelOrder(uint64_t orderId) {
    auto it = index_.find(orderId);
    if (it == index_.end()) return false;  // unknown, filled, or cancelled

    const Locator loc = it->second;
    if (loc.side == Side::BID) removeFromSide(bids_, loc);
    else                       removeFromSide(asks_, loc);
    index_.erase(it);
    return true;
}

template <typename MapT>
void OrderBook::removeFromSide(MapT& sideMap, const Locator& loc) {
    auto levelIt = sideMap.find(loc.price);  // exists by invariant
    Level& level = levelIt->second;
    level.totalQty -= loc.it->remaining();
    level.orders.erase(loc.it);
    if (level.orders.empty()) sideMap.erase(levelIt);  // price-level cleanup
}

bool OrderBook::modifyOrder(uint64_t orderId, uint64_t newQty) {
    auto it = index_.find(orderId);
    if (it == index_.end()) return false;

    Order& order = *it->second.it;
    const uint64_t open = order.remaining();
    if (newQty == 0 || newQty >= open) return false;  // reduce-only

    const uint64_t delta = open - newQty;
    order.quantity -= delta;  // filledQty untouched; open quantity = newQty
    if (it->second.side == Side::BID) bids_.find(it->second.price)->second.totalQty -= delta;
    else                              asks_.find(it->second.price)->second.totalQty -= delta;
    return true;
}

// ---------------------------------------------------------------------------
// read API
// ---------------------------------------------------------------------------

BookSnapshot OrderBook::getSnapshot(int depth) const {
    BookSnapshot snap;
    if (depth <= 0) depth = 0;

    int taken = 0;
    for (const auto& kv : bids_) {
        if (taken++ >= depth) break;
        snap.bids.push_back(PriceLevel{kv.first, kv.second.totalQty,
                                       static_cast<uint64_t>(kv.second.orders.size())});
    }
    taken = 0;
    for (const auto& kv : asks_) {
        if (taken++ >= depth) break;
        snap.asks.push_back(PriceLevel{kv.first, kv.second.totalQty,
                                       static_cast<uint64_t>(kv.second.orders.size())});
    }

    const auto bid = getBestBid();
    const auto ask = getBestAsk();
    if (bid && ask) {
        snap.spread   = *ask - *bid;
        snap.midPrice = (*ask + *bid) / 2.0;
    }
    return snap;
}

std::optional<double> OrderBook::getBestBid() const {
    if (bids_.empty()) return std::nullopt;
    return bids_.begin()->first;
}

std::optional<double> OrderBook::getBestAsk() const {
    if (asks_.empty()) return std::nullopt;
    return asks_.begin()->first;
}

std::optional<double> OrderBook::getSpread() const {
    const auto bid = getBestBid();
    const auto ask = getBestAsk();
    if (!bid || !ask) return std::nullopt;
    return *ask - *bid;
}

std::optional<double> OrderBook::getMidPrice() const {
    const auto bid = getBestBid();
    const auto ask = getBestAsk();
    if (!bid || !ask) return std::nullopt;
    return (*ask + *bid) / 2.0;
}

// ---------------------------------------------------------------------------
// matching-engine interface
// ---------------------------------------------------------------------------

const Order* OrderBook::frontOrder(Side restingSide) const {
    if (restingSide == Side::BID) {
        if (bids_.empty()) return nullptr;
        return &bids_.begin()->second.orders.front();
    }
    if (asks_.empty()) return nullptr;
    return &asks_.begin()->second.orders.front();
}

OrderBook::FillResult OrderBook::fillFront(Side restingSide, uint64_t maxQty) {
    if (restingSide == Side::BID) return fillFrontOn(bids_, maxQty);
    return fillFrontOn(asks_, maxQty);
}

template <typename MapT>
OrderBook::FillResult OrderBook::fillFrontOn(MapT& sideMap, uint64_t maxQty) {
    FillResult result;
    if (sideMap.empty() || maxQty == 0) return result;

    auto levelIt  = sideMap.begin();
    Level& level  = levelIt->second;
    Order& resting = level.orders.front();

    const uint64_t fillQty = std::min<uint64_t>(maxQty, resting.remaining());
    resting.filledQty += fillQty;
    resting.status = (resting.remaining() == 0) ? OrderStatus::FILLED
                                                : OrderStatus::PARTIALLY_FILLED;
    level.totalQty -= fillQty;

    result.qty     = fillQty;
    result.resting = resting;  // copy AFTER the fill is applied

    if (resting.remaining() == 0) {
        index_.erase(resting.orderId);
        level.orders.pop_front();
        if (level.orders.empty()) sideMap.erase(levelIt);  // price-level cleanup
    }
    return result;
}

uint64_t OrderBook::quantityAvailableFor(const Order& aggressor) const {
    const uint64_t needed = aggressor.remaining();
    uint64_t available = 0;

    auto walk = [&](const auto& sideMap) {
        for (const auto& kv : sideMap) {
            const double levelPrice = kv.first;
            if (aggressor.type == OrderType::LIMIT) {
                const bool crosses = (aggressor.side == Side::BID)
                                         ? priceLe(levelPrice, aggressor.price)
                                         : priceGe(levelPrice, aggressor.price);
                if (!crosses) return;  // levels are price-ordered: nothing further crosses
            }
            for (const Order& resting : kv.second.orders) {
                if (aggressor.participantId != 0 &&
                    resting.participantId == aggressor.participantId) {
                    return;  // STP wall: matching would cancel the aggressor here
                }
                available += resting.remaining();
                if (available >= needed) return;
            }
        }
    };

    if (aggressor.side == Side::BID) walk(asks_);
    else                             walk(bids_);
    return available;
}

// ---------------------------------------------------------------------------
// introspection
// ---------------------------------------------------------------------------

bool OrderBook::containsOrder(uint64_t orderId) const {
    return index_.find(orderId) != index_.end();
}

std::optional<Order> OrderBook::getOrder(uint64_t orderId) const {
    auto it = index_.find(orderId);
    if (it == index_.end()) return std::nullopt;
    return *it->second.it;
}

std::size_t OrderBook::openOrderCount() const { return index_.size(); }

std::size_t OrderBook::levelCount(Side side) const {
    return side == Side::BID ? bids_.size() : asks_.size();
}

std::vector<uint64_t> OrderBook::openOrderIds() const {
    std::vector<uint64_t> ids;
    ids.reserve(index_.size());
    for (const auto& kv : index_) ids.push_back(kv.first);
    return ids;
}

bool OrderBook::validateIntegrity(std::string* error) const {
    std::string err;
    std::size_t counted = 0;

    auto checkSide = [&](const auto& sideMap, Side expectedSide) -> bool {
        for (const auto& kv : sideMap) {
            const Level& level = kv.second;
            if (level.orders.empty()) { err = "empty price level was not erased"; return false; }

            uint64_t sumQty = 0;
            uint64_t lastTimestamp = 0;
            for (const Order& o : level.orders) {
                if (o.side != expectedSide) { err = "order resting on the wrong side"; return false; }
                if (!priceEq(o.price, kv.first)) { err = "order price differs from its level price"; return false; }
                if (o.remaining() == 0) { err = "fully filled order still resting"; return false; }
                if (o.status != OrderStatus::OPEN && o.status != OrderStatus::PARTIALLY_FILLED) {
                    err = "resting order carries a non-resting status";
                    return false;
                }
                if (o.timestamp < lastTimestamp) { err = "FIFO violated within a price level"; return false; }
                lastTimestamp = o.timestamp;

                auto idxIt = index_.find(o.orderId);
                if (idxIt == index_.end()) { err = "resting order missing from the id index"; return false; }
                if (&*idxIt->second.it != &o) { err = "id index locator points at the wrong order"; return false; }

                sumQty += o.remaining();
                ++counted;
            }
            if (sumQty != level.totalQty) {
                err = "cached level quantity drifted from the true sum";
                return false;
            }
        }
        return true;
    };

    bool ok = checkSide(bids_, Side::BID) && checkSide(asks_, Side::ASK);
    if (ok && counted != index_.size()) {
        err = "id index contains orphaned entries";
        ok = false;
    }
    if (ok) {
        const auto bid = getBestBid();
        const auto ask = getBestAsk();
        if (bid && ask && !priceLt(*bid, *ask)) {
            err = "book is crossed (best bid >= best ask)";
            ok = false;
        }
    }

    if (error) *error = ok ? std::string() : err;
    return ok;
}

}  // namespace lob
