/// @file research_report.hpp
/// @brief Streaming CSV and JSON sinks for research observations.
#pragma once

#include <array>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>

#include "olv/research.hpp"

namespace olv::research {

/// Controls how ordinal and explicitly supplied endpoint depth samples are emitted.
struct Settings {
    std::uint64_t depth_every = 0;  ///< Zero disables the depth index.
    std::size_t buckets = 5;       ///< Maximum occupied buckets per side and sample.
    std::int64_t bucket_ticks = 1;
    std::int64_t sweep_qty = 0;   ///< Zero disables hypothetical sweeps.
    bool contiguous_no = false;    ///< Treat skipped NO as an input continuity break.
};

/// Streams research artifacts beside the staged baseline report.
class ResearchReport {
public:
    /// Opens outputs in an existing staging directory.
    ResearchReport(const std::filesystem::path& stage, Settings settings);
    /// Observe a parsed event after applying it to its original order book.
    void parsed(std::size_t line, const Event& event, const RuleResult& result,
                const OrderBook& book, bool group_end);
    /// Record a malformed physical row and advance the global input epoch.
    void invalid(std::size_t line, std::string_view reason);
    /// Finalize the research summary and close all outputs, surfacing I/O errors.
    void finish();

private:
    struct Symbol {
        QuoteTracker tracker;
        std::optional<DepthIndex> depth;
        std::array<std::uint64_t, 5> state_rows{};
        std::array<std::uint64_t, 5> state_ns{};
        std::uint64_t rows = 0;
        std::uint64_t ofi_rows = 0;
        std::uint64_t regressions = 0;
        std::uint64_t breaks = 0;
        std::uint64_t samples = 0;
        std::uint64_t depth_rows = 0;
        std::uint64_t depth_overflows = 0;
    };

    void sample_depth(const Event& event, Symbol& symbol);

    std::filesystem::path stage_;
    Settings settings_;
    InputSequence sequence_;
    std::map<std::string, Symbol> symbols_;
    std::ofstream features_;
    std::ofstream diagnostics_;
    std::ofstream depth_;
    std::ofstream sweeps_;
    std::uint64_t gap_rows_ = 0;
    std::uint64_t skipped_no_ = 0;
    std::uint64_t parse_errors_ = 0;
};

}  // namespace olv::research
