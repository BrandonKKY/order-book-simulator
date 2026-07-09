// ============================================================================
// MATCHING ALGORITHM — PRICE-TIME PRIORITY
// (documented before implementation, per Step 0)
//
// An incoming ("aggressing") order is matched against the OPPOSITE side of
// the book under two nested priorities:
//
//   1. PRICE PRIORITY — best price first. An incoming BUY hits the lowest
//      ask; an incoming SELL hits the highest bid. The book's sorted maps
//      make the best level begin().
//   2. TIME PRIORITY  — within one price level, strict FIFO by arrival.
//      The level's list front is always the oldest live order; an older
//      order is NEVER skipped to fill a newer one at the same price.
//
// Match loop — one iteration per resting order consumed:
//   a. Look at the oldest order at the best opposite price level.
//   b. Stop if there is none, or (limit orders only) that level no longer
//      crosses the aggressor's limit price:
//        BID limit crosses asks priced at-or-below its limit;
//        ASK limit crosses bids priced at-or-above its limit.
//   c. SELF-TRADE PREVENTION: if the resting order belongs to the same
//      participant (both participantIds nonzero and equal), cancel the
//      aggressor's remainder. This is the "cancel-newest" policy; real
//      exchanges offer several (cancel-newest, cancel-oldest,
//      decrement-and-cancel) — documented below at the check itself.
//   d. Trade min(aggressor remaining, resting remaining) at the RESTING
//      order's price: the maker set the price, the aggressor receives any
//      improvement. (An aggressive buy limit at 101 hitting an ask at 100
//      trades at 100.)
//   e. Fully filled resting orders are popped; a level that empties is
//      erased immediately (stale empty levels are a classic bug — tested).
//
// Remainder handling after the loop:
//   LIMIT  GTC -> remainder rests on the book at the limit price
//   LIMIT  IOC -> remainder cancelled; never rests
//   LIMIT  FOK -> all-or-nothing; feasibility checked BEFORE any fill
//   MARKET IOC -> fill what the book has, cancel the remainder; never rests
//   MARKET FOK -> all-or-nothing against the whole book, same pre-check
//   MARKET GTC -> REJECTED with a clear reason: a market order can never
//                 rest, so "good till cancelled" is meaningless
//
// FOK PRE-CHECK (the classic trap): a wrong implementation matches
// greedily and cancels when it runs dry, leaving partial trades on the
// tape. Here, OrderBook::quantityAvailableFor() walks the book WITHOUT
// mutating it and sums the liquidity this aggressor can actually reach —
// bounded by its limit price, and stopping at the first same-participant
// order (self-trade prevention would cancel the aggressor there, making
// everything behind it unreachable). Matching begins only if the full
// quantity is reachable, so an infeasible FOK produces ZERO trades.
// ============================================================================

#include "MatchingEngine.hpp"

#include <algorithm>
#include <cmath>

namespace lob {

MatchResult MatchingEngine::makeRejection(Order order, std::string reason) const {
    MatchResult result;
    order.status = OrderStatus::CANCELLED;
    result.remainingOrder = order;
    result.wasRejected = true;
    result.rejectReason = std::move(reason);
    return result;
}

bool MatchingEngine::cancelOrder(uint64_t orderId) { return book_.cancelOrder(orderId); }

bool MatchingEngine::modifyOrder(uint64_t orderId, uint64_t newOpenQty) {
    return book_.modifyOrder(orderId, newOpenQty);
}

MatchResult MatchingEngine::submitOrder(Order order) {
    // Stamp from the logical clock so arrival order == timestamp order.
    if (order.timestamp == 0) order.timestamp = ++clock_;
    else                      clock_ = std::max(clock_, order.timestamp);

    // ---- CANCEL request --------------------------------------------------
    if (order.type == OrderType::CANCEL) {
        if (!book_.cancelOrder(order.orderId)) {
            return makeRejection(order,
                "cancel: order id not found (never existed, already filled, "
                "or already cancelled)");
        }
        MatchResult result;
        order.status = OrderStatus::CANCELLED;
        result.remainingOrder = order;
        return result;
    }

    // ---- validation --------------------------------------------------------
    if (order.quantity == 0)
        return makeRejection(order, "order quantity must be positive");
    if (order.filledQty != 0)
        return makeRejection(order, "new orders must arrive with filledQty == 0");
    if (seenIds_.count(order.orderId) != 0)
        return makeRejection(order, "duplicate order id");
    if (order.type == OrderType::LIMIT &&
        (!(order.price > 0.0) || !std::isfinite(order.price)))
        return makeRejection(order, "limit order requires a positive finite price");
    if (order.type == OrderType::MARKET && order.tif == TimeInForce::GTC)
        return makeRejection(order,
            "MARKET+GTC is undefined: a market order can never rest on the "
            "book, so 'good till cancelled' has no meaning. Use IOC or FOK.");

    seenIds_.insert(order.orderId);
    MatchResult result;

    // ---- FOK feasibility pre-check: BEFORE any fill ------------------------
    if (order.tif == TimeInForce::FOK) {
        if (book_.quantityAvailableFor(order) < order.quantity) {
            order.status = OrderStatus::CANCELLED;  // killed: zero trades
            result.remainingOrder = order;
            return result;
        }
    }

    // ---- match loop ---------------------------------------------------------
    const Side restingSide = (order.side == Side::BID) ? Side::ASK : Side::BID;
    bool stpCancelled = false;

    while (order.remaining() > 0) {
        const Order* resting = book_.frontOrder(restingSide);
        if (resting == nullptr) break;  // opposite side exhausted

        if (order.type == OrderType::LIMIT) {
            const bool crosses = (order.side == Side::BID)
                                     ? priceGe(order.price, resting->price)
                                     : priceLe(order.price, resting->price);
            if (!crosses) break;
        }

        // Self-trade prevention, cancel-newest policy: the AGGRESSOR is
        // cancelled and the resting order keeps its queue position. Real
        // exchanges offer alternatives — cancel-oldest (kill the resting
        // order instead) and decrement-and-cancel (shrink both) — this
        // simulator implements cancel-newest only.
        if (order.participantId != 0 &&
            resting->participantId == order.participantId) {
            stpCancelled = true;
            break;
        }

        const OrderBook::FillResult fill = book_.fillFront(restingSide, order.remaining());
        order.filledQty += fill.qty;

        Trade trade;
        trade.tradeId   = nextTradeId_++;
        trade.price     = fill.resting.price;  // maker's price
        trade.quantity  = fill.qty;
        trade.timestamp = order.timestamp;
        if (order.side == Side::BID) {
            trade.buyOrderId  = order.orderId;
            trade.sellOrderId = fill.resting.orderId;
        } else {
            trade.buyOrderId  = fill.resting.orderId;
            trade.sellOrderId = order.orderId;
        }
        result.trades.push_back(trade);
        tradeLog_.push_back(trade);
    }

    // ---- remainder handling -------------------------------------------------
    if (order.remaining() == 0) {
        order.status = OrderStatus::FILLED;
    } else if (stpCancelled) {
        order.status = OrderStatus::CANCELLED;  // fills so far stand; remainder dies
    } else if (order.type == OrderType::MARKET) {
        order.status = OrderStatus::CANCELLED;  // IOC semantics; FOK can't reach here
    } else if (order.tif == TimeInForce::IOC || order.tif == TimeInForce::FOK) {
        // IOC: cancel remainder. FOK: unreachable given the pre-check, kept
        // as defense in depth — an FOK must never rest.
        order.status = OrderStatus::CANCELLED;
    } else {
        // LIMIT GTC remainder rests on the book.
        order.status = (order.filledQty > 0) ? OrderStatus::PARTIALLY_FILLED
                                             : OrderStatus::OPEN;
        book_.addOrder(order);
    }

    result.remainingOrder = order;
    return result;
}

}  // namespace lob
