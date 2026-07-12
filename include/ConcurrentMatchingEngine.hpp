#pragma once
// ============================================================================
// ConcurrentMatchingEngine.hpp — thread-safe wrapper, coarse-grained locking.
//
// STRATEGY (decided and documented in PROGRESS_REPORT.md §S0 BEFORE this
// code was written): one std::shared_mutex guards the whole engine.
// Writes take exclusive ownership; reads take shared ownership.
//
// WHY COARSE-GRAINED, NOT PER-LEVEL LOCKS OR LOCK-FREE
//   * Matching is a multi-structure transaction: one market order sweeps
//     MANY price levels and mutates both maps, the ID index, per-level
//     aggregates, the trade tape, and the engine clock. The FOK pre-check
//     is check-then-act across an unbounded set of levels — under
//     per-level locking its answer can be invalidated between the check
//     and the fill unless every crossed level, both maps, and the index
//     are all held simultaneously in a global order for the whole
//     operation. At that point "fine-grained" has quietly become
//     coarse-grained with deadlock risk added.
//   * One lock yields a one-paragraph linearization argument: every
//     mutation happens under exclusive ownership, every read under shared
//     ownership, so every observable state is a state that existed between
//     two complete operations. Torn reads (crossed book, drifted
//     aggregates, partial FOK) are impossible by construction, and the
//     single-threaded 12-test gate transfers to this engine verbatim.
//   * Real matching engines sidestep the problem architecturally: one
//     single-writer matching thread per instrument fed by lock-free queues
//     (LMAX-style). The honest production answer is a different
//     architecture, not a cleverer mutex — see README "Concurrency".
//
// WHY std::shared_mutex INSTEAD OF PLAIN std::mutex
//   Snapshot/best-price readers overlap each other instead of queueing
//   (the reader-writer stress test runs 8 readers against 4 writers).
//   Trade-off, stated plainly: shared_mutex has higher uncontended
//   overhead than std::mutex, and for a write-dominated load a plain
//   mutex would be marginally faster. Measured honestly in
//   latency_benchmark.
//
// WHY A WRAPPER, NOT A FLAG INSIDE OrderBook
//   The single-threaded classes stay byte-for-byte untouched (this
//   session's regression gate), single-threaded users pay zero lock
//   overhead, and the existing correctness gate + demo compile against
//   exactly the code they always tested.
//
// CONTRACT: all concurrent access must go through this class's methods.
// engineUnsynchronized() exposes the inner engine for single-threaded
// inspection ONLY — e.g. in tests after every worker thread has joined.
// ============================================================================

#include <cstdint>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>

#include "MatchingEngine.hpp"

namespace lob {

class ConcurrentMatchingEngine {
public:
    // ---- writes: exclusive lock -------------------------------------------
    MatchResult submitOrder(Order order) {
        std::lock_guard<std::shared_mutex> lock(mutex_);
        return engine_.submitOrder(order);
    }

    bool cancelOrder(uint64_t orderId) {
        std::lock_guard<std::shared_mutex> lock(mutex_);
        return engine_.cancelOrder(orderId);
    }

    bool modifyOrder(uint64_t orderId, uint64_t newOpenQty) {
        std::lock_guard<std::shared_mutex> lock(mutex_);
        return engine_.modifyOrder(orderId, newOpenQty);
    }

    // ---- reads: shared lock (readers overlap; excluded only by writers) ----
    BookSnapshot getSnapshot(int depth) const {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        return engine_.book().getSnapshot(depth);
    }

    std::optional<double> getBestBid() const {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        return engine_.book().getBestBid();
    }

    std::optional<double> getBestAsk() const {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        return engine_.book().getBestAsk();
    }

    std::optional<double> getSpread() const {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        return engine_.book().getSpread();
    }

    std::size_t openOrderCount() const {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        return engine_.book().openOrderCount();
    }

    bool containsOrder(uint64_t orderId) const {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        return engine_.book().containsOrder(orderId);
    }

    std::optional<Order> getOrder(uint64_t orderId) const {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        return engine_.book().getOrder(orderId);
    }

    std::size_t tradeCount() const {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        return engine_.tradeLog().size();
    }

    bool validateIntegrity(std::string* error = nullptr) const {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        return engine_.book().validateIntegrity(error);
    }

    // ---- single-threaded escape hatch (see contract in header comment) -----
    MatchingEngine&       engineUnsynchronized()       { return engine_; }
    const MatchingEngine& engineUnsynchronized() const { return engine_; }

private:
    mutable std::shared_mutex mutex_;
    MatchingEngine engine_;
};

}  // namespace lob
