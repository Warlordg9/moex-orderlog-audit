#include "olv/research.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <utility>

namespace olv::research {
namespace {

QuoteState classify(const Quote& quote) {
    if (!quote.bid && !quote.ask) return QuoteState::Empty;
    if (!quote.bid || !quote.ask) return QuoteState::OneSided;
    if (quote.bid->price_ticks < quote.ask->price_ticks) return QuoteState::Open;
    if (quote.bid->price_ticks == quote.ask->price_ticks) return QuoteState::Locked;
    return QuoteState::Crossed;
}

Flow contributions(const Quote& before, const Quote& after) {
    const auto& [old_bid, old_ask] = before;
    const auto& [bid, ask] = after;
    return {
        (bid->price_ticks >= old_bid->price_ticks ? bid->volume : 0) -
            (bid->price_ticks <= old_bid->price_ticks ? old_bid->volume : 0),
        (ask->price_ticks >= old_ask->price_ticks ? old_ask->volume : 0) -
            (ask->price_ticks <= old_ask->price_ticks ? ask->volume : 0),
    };
}

std::optional<std::int64_t> checked_add(std::optional<std::int64_t> a,
                                        std::optional<std::int64_t> b) {
    if (!a || !b || *a > std::numeric_limits<std::int64_t>::max() - *b) {
        return std::nullopt;
    }
    return *a + *b;
}

std::int64_t bucket_index(std::int64_t ticks, std::int64_t width, Side side) {
    return ticks / width + (side == Side::Sell && ticks % width != 0);
}

template<class Iterator>
void visit_buckets(Iterator it, Iterator end, Side side, std::int64_t width,
                   std::size_t limit, const std::function<void(const DepthBucket&)>& emit) {
    std::optional<std::int64_t> cumulative = 0;
    for (std::size_t rank = 0; rank < limit && it != end; ++rank) {
        const auto near = it->first;
        const auto index = bucket_index(near, width, side);
        DepthBucket row{index, near, near, 0, 0, std::nullopt};
        do {
            row.far_ticks = it->first;
            ++row.levels;
            row.volume = checked_add(row.volume, it->second);
            ++it;
        } while (it != end && bucket_index(it->first, width, side) == index);
        cumulative = checked_add(cumulative, row.volume);
        row.cumulative = cumulative;
        emit(row);
    }
}

template<class Iterator>
Sweep walk_liquidity(Iterator it, Iterator end, std::int64_t quantity) {
    Sweep result;
    while (it != end && result.filled < quantity) {
        const auto [price, available] = *it++;
        const auto taken = std::min(quantity - result.filled, available);
        result.filled += taken;
        result.worst_ticks = price;
        if (price > std::numeric_limits<std::int64_t>::max() / taken) {
            result.tick_notional.reset();
        } else {
            result.tick_notional = checked_add(result.tick_notional, price * taken);
        }
    }
    return result;
}

}  // namespace

Observation QuoteTracker::observe(Quote quote, std::int64_t time_ns, Outcome outcome,
                                  std::uint64_t input_epoch) {
    const auto state = classify(quote);
    Observation out{state, std::nullopt, std::nullopt, std::nullopt, std::nullopt};
    if (quote.bid && quote.ask) out.spread_ticks = quote.ask->price_ticks - quote.bid->price_ticks;

    out.time_regression = watermark_ && time_ns < *watermark_;
    out.input_break = watermark_ && input_epoch != previous_epoch_;
    const bool clean = outcome == Outcome::Pass && !out.time_regression;
    if (clean && previous_clean_ && !out.input_break) {
        const auto previous_state = classify(previous_);
        out.previous_state = previous_state;
        out.elapsed_ns = time_ns - previous_time_;
        if (state == QuoteState::Open && previous_state == QuoteState::Open) {
            out.ofi = contributions(previous_, quote);
        }
    }
    watermark_ = std::max(watermark_.value_or(time_ns), time_ns);
    previous_ = std::move(quote);
    previous_time_ = time_ns;
    previous_epoch_ = input_epoch;
    previous_clean_ = clean;
    return out;
}

const char* state_name(QuoteState state) {
    switch (state) {
        case QuoteState::Empty: return "empty";
        case QuoteState::OneSided: return "one_sided";
        case QuoteState::Open: return "open";
        case QuoteState::Locked: return "locked";
        case QuoteState::Crossed: return "crossed";
    }
    throw std::logic_error("invalid quote state");
}

std::int64_t InputSequence::accept(std::int64_t no, bool contiguous) {
    if (no <= previous_no_) throw std::logic_error("non-increasing accepted NO");
    const auto gap = previous_no_ ? no - previous_no_ - 1 : 0;
    if (gap && contiguous) ++epoch_;
    previous_no_ = no;
    return gap;
}

void DepthIndex::apply(const Event& event, const RuleResult& result) {
    const auto volume = result.applied_volume;
    if (volume == 0 || event.price_ticks == 0) return;
    auto& levels = event.side == Side::Buy ? bids_ : asks_;
    if (event.action == Action::Add) {
        const auto it = levels.lower_bound(event.price_ticks);
        if (it == levels.end() || it->first != event.price_ticks) {
            levels.emplace_hint(it, event.price_ticks, volume);
        } else if (const auto sum = checked_add(it->second, volume)) {
            it->second = *sum;
        } else {
            throw std::logic_error("depth index level overflow");
        }
    } else {
        const auto it = levels.find(event.price_ticks);
        if (it == levels.end() || it->second < volume) {
            throw std::logic_error("depth index quantity mismatch");
        }
        it->second -= volume;
        if (it->second == 0) levels.erase(it);
    }
}

Quote DepthIndex::quote() const {
    Quote result;
    if (!bids_.empty()) result.bid = Level{bids_.rbegin()->first, bids_.rbegin()->second};
    if (!asks_.empty()) result.ask = Level{asks_.begin()->first, asks_.begin()->second};
    return result;
}

void DepthIndex::visit(Side side, std::int64_t width, std::size_t limit,
                       const std::function<void(const DepthBucket&)>& emit) const {
    if (width <= 0) throw std::invalid_argument("bucket width must be positive");
    if (side == Side::Buy) {
        visit_buckets(bids_.rbegin(), bids_.rend(), side, width, limit, emit);
    } else {
        visit_buckets(asks_.begin(), asks_.end(), side, width, limit, emit);
    }
}

Sweep DepthIndex::sweep(Side aggressor, std::int64_t quantity) const {
    if (quantity <= 0) throw std::invalid_argument("sweep quantity must be positive");
    if (aggressor == Side::Buy) return walk_liquidity(asks_.begin(), asks_.end(), quantity);
    return walk_liquidity(bids_.rbegin(), bids_.rend(), quantity);
}

}  // namespace olv::research
