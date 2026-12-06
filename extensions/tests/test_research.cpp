#include "olv/research.hpp"

#include <cstdlib>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace olv::research {
namespace {

constexpr auto kMax = std::numeric_limits<std::int64_t>::max();

void expect(bool ok, const char* what) {
    if (!ok) throw std::runtime_error(what);
}

Quote quote(std::int64_t bid, std::int64_t bid_qty, std::int64_t ask, std::int64_t ask_qty) {
    return {Level{bid, bid_qty}, Level{ask, ask_qty}};
}

void features() {
    QuoteTracker tracker;
    auto row = tracker.observe(quote(100, 10, 103, 20), 10, Outcome::Pass, 0);
    expect(row.state == QuoteState::Open && row.spread_ticks == 3 && !row.ofi,
           "first open state");
    row = tracker.observe(quote(100, 14, 103, 12), 10, Outcome::Pass, 0);
    expect(row.elapsed_ns == 0 && row.previous_state == QuoteState::Open &&
           row.ofi && row.ofi->bid == 4 && row.ofi->ask == 8, "same time and same prices");
    row = tracker.observe(quote(99, 3, 104, 8), 13, Outcome::Pass, 0);
    expect(row.elapsed_ns == 3 && row.ofi &&
           row.ofi->bid == -14 && row.ofi->ask == 12, "worsening bid and rising ask");
    row = tracker.observe(quote(100, kMax, 103, kMax), 15, Outcome::Pass, 0);
    expect(row.ofi && row.ofi->bid == kMax && row.ofi->ask == -kMax, "improving prices");
    row = tracker.observe(quote(100, kMax, 100, 1), 18, Outcome::Pass, 0);
    expect(row.state == QuoteState::Locked && row.spread_ticks == 0 && !row.ofi &&
           row.elapsed_ns == 3, "locked state");
    row = tracker.observe(quote(101, 4, 100, 1), 19, Outcome::Pass, 0);
    expect(row.state == QuoteState::Crossed && row.spread_ticks == -1 && !row.ofi,
           "crossed state");
    row = tracker.observe({Level{101, 4}, {}}, 20, Outcome::Pass, 0);
    expect(row.state == QuoteState::OneSided && !row.spread_ticks && !row.ofi, "one side");
    row = tracker.observe({}, 21, Outcome::Pass, 0);
    expect(row.state == QuoteState::Empty && row.previous_state == QuoteState::OneSided,
           "empty state");

    QuoteTracker large;
    large.observe(quote(1, 1, 4, kMax), 0, Outcome::Pass, 0);
    row = large.observe(quote(2, kMax, 5, 1), 1, Outcome::Pass, 0);
    expect(row.ofi && row.ofi->bid == kMax && row.ofi->ask == kMax, "two exact OFI terms");
}

void continuity() {
    QuoteTracker tracker;
    const auto open = quote(10, 3, 11, 2);
    tracker.observe(open, 10, Outcome::Pass, 0);
    auto row = tracker.observe(open, 7, Outcome::Pass, 0);
    expect(row.time_regression && !row.elapsed_ns && !row.ofi, "time regression");
    expect(tracker.observe(open, 9, Outcome::Pass, 0).time_regression, "high watermark");
    row = tracker.observe(open, 10, Outcome::Pass, 0);
    expect(!row.time_regression && !row.ofi, "first recovered event anchors");
    expect(tracker.observe(open, 12, Outcome::Pass, 0).ofi.has_value(), "time recovery");
    row = tracker.observe(open, 13, Outcome::Pass, 1);
    expect(row.input_break && !row.ofi, "global input break");
    expect(tracker.observe(open, 14, Outcome::Pass, 1).ofi.has_value(), "epoch recovery");
    for (const auto outcome : {Outcome::Reject, Outcome::Repair, Outcome::Quarantine}) {
        expect(!tracker.observe(open, 15, outcome, 1).ofi, "non-pass cannot emit OFI");
        expect(!tracker.observe(open, 16, Outcome::Pass, 1).ofi, "re-anchor after non-pass");
        expect(tracker.observe(open, 16, Outcome::Pass, 1).ofi.has_value(), "resumed transition");
    }

    InputSequence seq;
    expect(seq.accept(10, true) == 0, "unknown leading sequence");
    expect(seq.accept(16, false) == 5 && seq.epoch() == 0, "observational gap");
    seq.invalid_row();
    expect(seq.accept(17, true) == 0 && seq.epoch() == 1, "malformed boundary");
    expect(seq.accept(kMax, true) == kMax - 18 && seq.epoch() == 2, "strict gap at int64 bound");
}

void depth() {
    DepthIndex index;
    OrderBook book;
    auto apply = [&](std::int64_t id, Side side, Action action,
                     std::int64_t price, std::int64_t qty) {
        Event event;
        event.order_no = id;
        event.side = side;
        event.action = action;
        event.price_ticks = price;
        event.volume = qty;
        const auto result = book.apply(event);
        index.apply(event, result);
        expect(index.quote() == Quote{book.best_bid(), book.best_ask()}, "BBO comparison");
        return result;
    };
    auto buckets = [&](Side side, std::int64_t width, std::size_t limit) {
        std::vector<DepthBucket> rows;
        index.visit(side, width, limit, [&](const DepthBucket& row) { rows.push_back(row); });
        return rows;
    };
    apply(1, Side::Buy, Action::Add, 102, 7);
    apply(2, Side::Buy, Action::Add, 101, 4);
    apply(3, Side::Buy, Action::Add, 98, 3);
    apply(4, Side::Sell, Action::Add, 103, 12);
    apply(5, Side::Sell, Action::Add, 104, 2);
    apply(6, Side::Sell, Action::Add, 106, 1);
    apply(7, Side::Buy, Action::Add, 0, 500);
    apply(7, Side::Buy, Action::Fill, 0, 200);

    auto rows = buckets(Side::Buy, 5, 2);
    expect(rows.size() == 2 && rows[0].index == 20 && rows[0].near_ticks == 102 &&
           rows[0].far_ticks == 101 && rows[0].levels == 2 && rows[0].volume == 11 &&
           rows[1].volume == 3 && rows[1].cumulative == 14, "bid bucket and cumulative");
    rows = buckets(Side::Sell, 5, 1);
    expect(rows.size() == 1 && rows[0].index == 21 && rows[0].near_ticks == 103 &&
           rows[0].far_ticks == 104 && rows[0].volume == 14, "complete first ask bucket");
    const auto buy = index.sweep(Side::Buy, 13);
    expect(buy.filled == 13 && buy.worst_ticks == 104 && buy.tick_notional == 1340,
           "buy takes best asks in price order");
    const auto sell = index.sweep(Side::Sell, 100);
    expect(sell.filled == 14 && sell.worst_ticks == 98 && sell.tick_notional == 1412,
           "sell partial fill");
    apply(4, Side::Sell, Action::Fill, 103, 7);
    expect(apply(4, Side::Sell, Action::Cancel, 103, 1).applied_volume == 5, "repair residual");
    expect(apply(4, Side::Sell, Action::Fill, 103, 1).applied_volume == 0, "quarantine");
    expect(apply(5, Side::Sell, Action::Add, 104, 1).applied_volume == 0, "duplicate");
    rows = buckets(Side::Sell, 1, 4);
    expect(rows.size() == 2 && rows[0].near_ticks == 104 && rows[1].cumulative == 3,
           "depth after removal");

    apply(8, Side::Sell, Action::Add, kMax, kMax);
    expect(apply(9, Side::Sell, Action::Add, kMax, 1).applied_volume == 0, "level overflow");
    rows = buckets(Side::Sell, 10, 4);
    expect(rows.size() == 2 && rows[1].index == kMax / 10 + 1 && rows[1].volume == kMax &&
           !rows[1].cumulative, "ask index past int64 multiplied tick and cumulative overflow");
    const auto overflow = index.sweep(Side::Buy, 5);
    expect(overflow.filled == 5 && overflow.worst_ticks == kMax && !overflow.tick_notional,
           "sweep notional overflow");
    rows = buckets(Side::Sell, kMax, 1);
    expect(rows.size() == 1 && !rows[0].volume && !rows[0].cumulative, "bucket sum overflow");
}

}  // namespace
}  // namespace olv::research

int main() {
    try {
        olv::research::features();
        olv::research::continuity();
        olv::research::depth();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
