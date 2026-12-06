/// @file research.hpp
/// @brief Causal BBO features, sequence diagnostics and sampled visible depth.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>

#include "olv/order_book.hpp"

namespace olv::research {

/// Best visible bid and ask, as published by the replay engine.
struct Quote {
    std::optional<Level> bid;
    std::optional<Level> ask;

    friend bool operator==(const Quote&, const Quote&) = default;
};

/// Exact two-sided spread status after a source row.
enum class QuoteState { Empty, OneSided, Open, Locked, Crossed };

/// OFI contributions in source volume units. Sum in a suitably wide integer.
struct Flow {
    std::int64_t bid;
    std::int64_t ask;
};

/// Current state and causal analytics for one instrument row.
struct Observation {
    QuoteState state;
    std::optional<std::int64_t> spread_ticks;
    std::optional<Flow> ofi;
    std::optional<std::int64_t> elapsed_ns;
    std::optional<QuoteState> previous_state;
    bool time_regression = false;   ///< Current TIME lies below the per-symbol high watermark.
    bool input_break = false;       ///< An input break occurred since this symbol's prior row.
};

/// State for one instrument in one trading day, consumed in accepted source order.
class QuoteTracker {
public:
    /// Observe the applied book state. Advance input_epoch on untrusted input boundaries.
    Observation observe(Quote quote, std::int64_t time_ns, Outcome outcome,
                        std::uint64_t input_epoch);

private:
    Quote previous_;
    std::optional<std::int64_t> watermark_;
    std::int64_t previous_time_ = 0;
    std::uint64_t previous_epoch_ = 0;
    bool previous_clean_ = false;
};

/// Stable CSV name for a quote state.
const char* state_name(QuoteState state);

/// Sparse input diagnostics across accepted physical rows. Gaps may be intentional.
class InputSequence {
public:
    /// A malformed row invalidates the next transition of each instrument with prior history.
    void invalid_row() { ++epoch_; }
    /// Returns skipped NO count since the previous accepted row. NO must increase.
    std::int64_t accept(std::int64_t no, bool contiguous);
    /// Epoch shared by instrument trackers. Only equality with prior values is meaningful.
    std::uint64_t epoch() const { return epoch_; }

private:
    std::int64_t previous_no_ = 0;
    std::uint64_t epoch_ = 0;
};

/// One occupied bucket, with exact integer bucket index and observed extrema.
/// An absent volume or cumulative volume means the sum exceeded int64.
struct DepthBucket {
    std::int64_t index;
    std::int64_t near_ticks;
    std::int64_t far_ticks;
    std::size_t levels;
    std::optional<std::int64_t> volume;
    std::optional<std::int64_t> cumulative;
};

/// Visible-book execution of a hypothetical immediate order at one snapshot.
struct Sweep {
    std::int64_t filled = 0;
    std::optional<std::int64_t> worst_ticks;
    std::optional<std::int64_t> tick_notional = 0;  ///< Empty on int64 overflow.
};

/// Streaming aggregate index, updated by the original engine's applied volume.
class DepthIndex {
public:
    /// Apply a replay delta. Throws on a violated level invariant.
    void apply(const Event& event, const RuleResult& result);
    /// Read both best levels for a cross-check against the original book.
    Quote quote() const;
    /// Emit up to limit occupied buckets from best outward, with width in instrument ticks.
    void visit(Side side, std::int64_t width, std::size_t limit,
               const std::function<void(const DepthBucket&)>& emit) const;

    /// Walk the opposite side from the best price. Requires positive requested quantity.
    Sweep sweep(Side aggressor, std::int64_t quantity) const;

private:
    using Levels = std::map<std::int64_t, std::int64_t>;
    Levels bids_;
    Levels asks_;
};

}  // namespace olv::research
