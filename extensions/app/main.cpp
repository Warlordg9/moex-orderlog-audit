#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#ifdef __linux__
#include <fcntl.h>
#include <linux/fs.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include "boundaries.hpp"
#include "input_manifest.hpp"
#include "input_stream.hpp"
#include "olv/normalize.hpp"
#include "report.hpp"
#include "research_report.hpp"

namespace olv::research {
namespace {

namespace fs = std::filesystem;

constexpr std::string_view kUsage =
    "usage: olv_research INPUT --out NEW_DIR [--step N | --instruments FILE]\n"
    "       [--source-id ID] [--manifest FILE] [--boundaries FILE]\n"
    "       [--audit-only | [--contiguous-no] [--depth-every N [--buckets K]\n"
    "       [--bucket-ticks W] [--sweep-qty Q]]]\n"
    "INPUT is a canonical Type A CSV filename or - for stdin.\n";

struct Options {
    std::string input;
    fs::path output;
    std::string step = "0.01";
    fs::path metadata;
    fs::path boundaries;
    fs::path manifest;
    std::string source;
    Settings settings;
    bool audit_only = false;
};

template<class Integer>
Integer positive_integer(std::string_view text, std::string_view arg) {
    Integer value{};
    const auto [pos, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || pos != text.data() + text.size() || value <= 0) {
        throw std::invalid_argument("expected positive integer for " + std::string(arg));
    }
    return value;
}

Options parse_options(int argc, char** argv) {
    if (argc < 2 || argv[1][0] == '\0' || std::string_view(argv[1]).starts_with("--")) {
        throw std::invalid_argument("missing input");
    }
    Options opts;
    opts.input = argv[1];
    std::set<std::string_view> seen;
    for (int i = 2; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (!seen.insert(arg).second) throw std::invalid_argument("repeated option");
        if (arg == "--audit-only") {
            opts.audit_only = true;
        } else if (arg == "--contiguous-no") {
            opts.settings.contiguous_no = true;
        } else {
            if (++i == argc || argv[i][0] == '\0' || std::string_view(argv[i]).starts_with("--")) {
                throw std::invalid_argument("missing option value for " + std::string(arg));
            }
            const std::string_view value = argv[i];
            if (arg == "--out") opts.output = value;
            else if (arg == "--step") opts.step = value;
            else if (arg == "--instruments") opts.metadata = value;
            else if (arg == "--manifest") opts.manifest = value;
            else if (arg == "--source-id") opts.source = value;
            else if (arg == "--boundaries") opts.boundaries = value;
            else if (arg == "--bucket-ticks") {
                opts.settings.bucket_ticks = positive_integer<std::int64_t>(value, arg);
            } else if (arg == "--sweep-qty") {
                opts.settings.sweep_qty = positive_integer<std::int64_t>(value, arg);
            } else if (arg == "--depth-every") {
                opts.settings.depth_every = positive_integer<std::uint64_t>(value, arg);
            } else if (arg == "--buckets") {
                opts.settings.buckets = positive_integer<std::size_t>(value, arg);
            } else {
                throw std::invalid_argument("unknown option " + std::string(arg));
            }
        }
    }
    if (opts.output.empty()) throw std::invalid_argument("--out is required");
    if (seen.contains("--step") && seen.contains("--instruments")) {
        throw std::invalid_argument("choose --step or --instruments");
    }
    if (parse_fixed(opts.step).value_or(0) <= 0) throw std::invalid_argument("invalid price step");
    if (opts.audit_only && (opts.settings.depth_every || opts.settings.contiguous_no)) {
        throw std::invalid_argument("research options require research output");
    }
    if (!opts.settings.depth_every &&
        (seen.contains("--bucket-ticks") || seen.contains("--buckets") ||
         opts.settings.sweep_qty)) {
        throw std::invalid_argument("depth sampling options require --depth-every");
    }
    if (opts.source.empty()) {
        opts.source = opts.input == "-" ? "stdin" : fs::path(opts.input).filename().string();
    }
    return opts;
}

// Both supported platforms provide an atomic, no-replace publish within one filesystem.
void publish_directory(const fs::path& stage, const fs::path& destination) {
#ifdef __APPLE__
    const auto result = ::renamex_np(stage.c_str(), destination.c_str(), RENAME_EXCL);
#elif defined(__linux__)
    const auto result = ::syscall(SYS_renameat2, AT_FDCWD, stage.c_str(), AT_FDCWD,
                                  destination.c_str(), RENAME_NOREPLACE);
#else
#error "olv_research requires macOS or Linux for exclusive directory publication"
#endif
    if (result != 0) {
        throw std::system_error(errno, std::generic_category(), "publish " + destination.string());
    }
}

class StagedOutput {
public:
    explicit StagedOutput(fs::path destination) : destination_(std::move(destination)) {
        while (destination_.filename().empty() && destination_ != destination_.parent_path()) {
            destination_ = destination_.parent_path();
        }
        if (fs::exists(fs::symlink_status(destination_))) {
            throw std::runtime_error("output already exists: " + destination_.string());
        }
        const auto parent = destination_.parent_path();
        if (!parent.empty()) fs::create_directories(parent);
        auto pattern = (parent / ".olv-research.partial.XXXXXX").string();
        if (!::mkdtemp(pattern.data())) {
            throw std::system_error(errno, std::generic_category(), "create staging directory");
        }
        path_ = std::move(pattern);
    }

    ~StagedOutput() {
        if (!path_.empty()) {
            std::error_code ignored;
            fs::remove_all(path_, ignored);
        }
    }

    StagedOutput(const StagedOutput&) = delete;
    StagedOutput& operator=(const StagedOutput&) = delete;

    const fs::path& path() const { return path_; }

    void publish() {
        publish_directory(path_, destination_);
        path_.clear();
    }

private:
    fs::path destination_;
    fs::path path_;
};

void run(const Options& opts) {
    InstrumentMap instruments;
    if (!opts.metadata.empty()) {
        std::ifstream config(opts.metadata);
        if (!config) throw std::runtime_error("cannot open " + opts.metadata.string());
        instruments = read_instruments(config);
    }
    std::optional<InputManifest> manifest;
    if (!opts.manifest.empty()) manifest = read_input_manifest(opts.manifest);
    InputBuffer buffer(opts.input);
    std::istream input(&buffer);
    input.exceptions(std::ios::badbit);
    std::optional<VerifiedInput> verified;
    if (manifest) verified.emplace(input);
    std::istream& in = verified ? static_cast<std::istream&>(*verified) : input;
    std::optional<Boundaries> boundaries;
    if (!opts.boundaries.empty()) boundaries.emplace(opts.boundaries);

    StagedOutput stage(opts.output);
    Report report(stage.path() / "audit", boundaries.has_value());
    Books books;
    std::optional<ResearchReport> research;
    if (!opts.audit_only) research.emplace(stage.path(), opts.settings);

    const auto on_event = [&](std::size_t line, const Event& event) {
        auto& book = books[event.seccode];
        const auto result = book.apply(event);
        report.parsed(line, event, result, book);
        const bool group_end = boundaries && boundaries->consume(event);
        if (group_end) report.group_end(line, event, book);
        if (research) research->parsed(line, event, result, book, group_end);
    };
    const auto on_error = [&](std::size_t line, std::string_view reason, std::string_view raw) {
        report.invalid(line, reason, raw);
        if (research) research->invalid(line, reason);
    };
    const auto counts = instruments.empty()
        ? stream_orderlog(in, opts.step, on_event, on_error)
        : stream_orderlog(in, instruments, on_event, on_error);
    if (in.bad() || (in.fail() && !in.eof())) throw std::runtime_error("input read failed");
    if (boundaries) boundaries->finish();
    if (verified) verified->verify(*manifest, counts.parsed + counts.rejected);
    report.finish(counts, books, opts.source, instruments, opts.step,
                  manifest ? &*manifest : nullptr);
    if (research) research->finish();
    report.publish();
    std::cout << "parsed events: " << counts.parsed << ", unparsable lines: " << counts.rejected
              << '\n' << std::flush;
    if (!std::cout) throw std::runtime_error("cannot write stdout");
    stage.publish();
}

}  // namespace

int cli(int argc, char** argv) {
    std::signal(SIGPIPE, SIG_IGN);
    std::signal(SIGXFSZ, SIG_IGN);
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--help") {
            std::cout << kUsage << std::flush;
            return std::cout ? EXIT_SUCCESS : EXIT_FAILURE;
        }
        run(parse_options(argc, argv));
    } catch (const std::exception& error) {
        std::cerr << "olv_research: " << error.what() << '\n' << kUsage;
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}

}  // namespace olv::research

int main(int argc, char** argv) {
    return olv::research::cli(argc, argv);
}
