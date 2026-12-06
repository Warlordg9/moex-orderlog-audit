#include "research_report.hpp"

#include <iomanip>
#include <stdexcept>

namespace olv::research {
namespace {

constexpr std::array kStates{QuoteState::Empty, QuoteState::OneSided, QuoteState::Open,
                             QuoteState::Locked, QuoteState::Crossed};

void open_output(std::ofstream& out, const std::filesystem::path& path) {
    out.exceptions(std::ios::failbit | std::ios::badbit);
    out.open(path, std::ios::binary);
}

void integer_field(std::ostream& out, std::optional<std::int64_t> value) {
    if (value) out << *value;
    out.put(',');
}

void state_totals(std::ostream& out, const std::array<std::uint64_t, 5>& counts) {
    out.put('{');
    for (std::size_t i = 0; i < counts.size(); ++i) {
        if (i) out.put(',');
        out << '"' << state_name(kStates[i]) << "\":" << counts[i];
    }
    out.put('}');
}

}  // namespace

ResearchReport::ResearchReport(const std::filesystem::path& stage, Settings settings)
    : stage_(stage), settings_(settings) {
    open_output(features_, stage / "features.csv");
    open_output(diagnostics_, stage / "stream_diagnostics.csv");
    features_ << "line,no,seccode,time_ns,outcome,quote_state,spread_ticks,queue_imbalance,"
                 "ofi_bid,ofi_ask,elapsed_ns,previous_state,time_regression,input_break,"
                 "confirmed_end,depth_sampled\n";
    features_ << std::fixed << std::setprecision(9);
    diagnostics_ << "line,no,seccode,kind,detail\n";
    if (settings_.depth_every) {
        open_output(depth_, stage / "depth.csv");
        depth_ << "no,seccode,side,rank,bucket_index,near_ticks,far_ticks,levels,"
                  "volume,cumulative_volume\n";
    }
    if (settings_.sweep_qty) {
        open_output(sweeps_, stage / "sweeps.csv");
        sweeps_ << "no,seccode,aggressor,requested,filled,worst_ticks,tick_notional\n";
    }
}

void ResearchReport::parsed(std::size_t line, const Event& e, const RuleResult& result,
                            const OrderBook& book, bool group_end) {
    const auto gap = sequence_.accept(e.no, settings_.contiguous_no);
    if (gap) {
        ++gap_rows_;
        skipped_no_ += static_cast<std::uint64_t>(gap);
        diagnostics_ << line << ',' << e.no << ',' << e.seccode << ",no_gap," << gap << '\n';
    }
    auto& symbol = symbols_[e.seccode];
    ++symbol.rows;
    const Quote quote{book.best_bid(), book.best_ask()};
    const auto observation = symbol.tracker.observe(quote, e.time_ns, result.outcome,
                                                     sequence_.epoch());
    ++symbol.state_rows[static_cast<std::size_t>(observation.state)];
    if (observation.elapsed_ns) {
        symbol.state_ns[static_cast<std::size_t>(*observation.previous_state)] +=
            static_cast<std::uint64_t>(*observation.elapsed_ns);
    }
    if (observation.ofi) ++symbol.ofi_rows;
    if (observation.input_break) ++symbol.breaks;
    if (observation.time_regression) {
        ++symbol.regressions;
        diagnostics_ << line << ',' << e.no << ',' << e.seccode
                     << ",time_below_high_watermark," << e.time_ns << '\n';
    }

    bool depth_sampled = false;
    if (settings_.depth_every) {
        if (!symbol.depth) symbol.depth.emplace();
        symbol.depth->apply(e, result);
        if (symbol.depth->quote() != quote) {
            throw std::logic_error("depth and replay BBO differ at NO " + std::to_string(e.no));
        }
        depth_sampled = group_end || symbol.rows % settings_.depth_every == 0;
        if (depth_sampled) {
            sample_depth(e, symbol);
            if (settings_.sweep_qty && observation.state == QuoteState::Open &&
                result.outcome == Outcome::Pass && !observation.time_regression &&
                !observation.input_break) {
                for (const Side side : {Side::Buy, Side::Sell}) {
                    const auto fill = symbol.depth->sweep(side, settings_.sweep_qty);
                    sweeps_ << e.no << ',' << e.seccode << ',' << (side == Side::Buy ? 'B' : 'S')
                            << ',' << settings_.sweep_qty << ',' << fill.filled << ',';
                    integer_field(sweeps_, fill.worst_ticks);
                    if (fill.tick_notional) sweeps_ << *fill.tick_notional;
                    sweeps_.put('\n');
                }
            }
        }
    }

    features_ << line << ',' << e.no << ',' << e.seccode << ',' << e.time_ns << ','
              << to_string(result.outcome) << ',' << state_name(observation.state) << ',';
    integer_field(features_, observation.spread_ticks);
    if (observation.state == QuoteState::Open) {
        const auto bid = static_cast<long double>(quote.bid->volume);
        const auto ask = static_cast<long double>(quote.ask->volume);
        features_ << (bid - ask) / (bid + ask);
    }
    features_.put(',');
    integer_field(features_, observation.ofi ? std::optional{observation.ofi->bid} : std::nullopt);
    integer_field(features_, observation.ofi ? std::optional{observation.ofi->ask} : std::nullopt);
    integer_field(features_, observation.elapsed_ns);
    if (observation.previous_state) features_ << state_name(*observation.previous_state);
    features_ << ',' << observation.time_regression << ',' << observation.input_break
              << ',' << group_end << ',' << depth_sampled << '\n';
}

void ResearchReport::sample_depth(const Event& e, Symbol& symbol) {
    ++symbol.samples;
    for (const Side side : {Side::Buy, Side::Sell}) {
        std::size_t rank = 0;
        symbol.depth->visit(side, settings_.bucket_ticks, settings_.buckets,
            [&](const DepthBucket& bucket) {
                ++symbol.depth_rows;
                if (!bucket.cumulative) ++symbol.depth_overflows;
                depth_ << e.no << ',' << e.seccode << ',' << (side == Side::Buy ? 'B' : 'S')
                       << ',' << ++rank << ',' << bucket.index << ',' << bucket.near_ticks
                       << ',' << bucket.far_ticks << ',' << bucket.levels << ',';
                integer_field(depth_, bucket.volume);
                if (bucket.cumulative) depth_ << *bucket.cumulative;
                depth_.put('\n');
            });
    }
}

void ResearchReport::invalid(std::size_t line, std::string_view reason) {
    sequence_.invalid_row();
    ++parse_errors_;
    diagnostics_ << line << ",,,parse_error," << reason << '\n';
}

void ResearchReport::finish() {
    features_.close();
    diagnostics_.close();
    if (depth_.is_open()) depth_.close();
    if (sweeps_.is_open()) sweeps_.close();
    std::ofstream out;
    open_output(out, stage_ / "research_report.json");
    out << "{\n  \"schema_version\":1,\n  \"contiguous_no\":" << std::boolalpha
        << settings_.contiguous_no << ",\n  \"depth_every\":" << settings_.depth_every
        << ",\n  \"buckets_per_side\":" << settings_.buckets
        << ",\n  \"bucket_ticks\":" << settings_.bucket_ticks
        << ",\n  \"sweep_qty\":" << settings_.sweep_qty
        << ",\n  \"gap_rows\":" << gap_rows_ << ",\n  \"skipped_no\":" << skipped_no_
        << ",\n  \"parse_errors\":" << parse_errors_ << ",\n  \"instruments\":{";
    bool first = true;
    for (const auto& [code, symbol] : symbols_) {
        if (!first) out.put(',');
        first = false;
        out << "\n    \"" << code << "\":{\"rows\":" << symbol.rows
            << ",\"ofi_rows\":" << symbol.ofi_rows << ",\"time_regressions\":" << symbol.regressions
            << ",\"input_breaks\":" << symbol.breaks << ",\"depth_samples\":" << symbol.samples
            << ",\"depth_rows\":" << symbol.depth_rows
            << ",\"depth_cumulative_overflows\":" << symbol.depth_overflows
            << ",\"state_rows\":";
        state_totals(out, symbol.state_rows);
        out << ",\"observed_state_ns\":";
        state_totals(out, symbol.state_ns);
        out.put('}');
    }
    out << "\n  }\n}\n";
    out.close();
}

}  // namespace olv::research
