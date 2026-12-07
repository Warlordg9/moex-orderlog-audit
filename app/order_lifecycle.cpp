#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <cerrno>
#ifdef __linux__
#include <fcntl.h>
#include <linux/fs.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace olv {
namespace {
namespace fs = std::filesystem;
using Int = std::int64_t;
using Row = std::vector<std::string>;

class Csv {
public:
    explicit Csv(std::istream& input) : input_(input) {
        if (input_.peek() == 0xef) {
            for (const unsigned char byte : std::string_view("\xef\xbb\xbf")) {
                if (input_.get() != byte) throw std::runtime_error("invalid UTF-8 BOM at line 1");
            }
        }
    }

    bool next() {
        fields.assign(1, {});
        start = physical_;
        bool read = false;
        bool quoted = false;
        bool closed = false;
        bool field_started = false;
        for (int c; (c = input_.get()) != EOF;) {
            read = true;
            if (quoted) {
                if (c == '"' && input_.peek() == '"') {
                    input_.get();
                } else if (c == '"') {
                    quoted = false;
                    closed = true;
                    continue;
                }
                fields.back() += static_cast<char>(c);
                if (c == '\n') ++physical_;
                continue;
            }
            if (c == ',') {
                fields.emplace_back();
                closed = field_started = false;
            } else if (c == '\n' || (c == '\r' && input_.peek() == '\n')) {
                if (c == '\r') input_.get();
                ++physical_;
                return true;
            } else if (closed || c == '\r' || (c == '"' && field_started)) {
                throw std::runtime_error("invalid CSV quoting");
            } else {
                field_started = true;
                if (c == '"') quoted = true;
                else fields.back() += static_cast<char>(c);
            }
        }
        if (input_.bad()) throw std::runtime_error("CSV read failed");
        if (quoted) throw std::runtime_error("unterminated quoted field");
        return read;
    }

    Row fields;
    std::uint64_t start = 1;

private:
    std::istream& input_;
    std::uint64_t physical_ = 1;
};

template<class T = Int>
T integer(std::string_view value, std::string_view name) {
    if (!value.empty()) {
        T result;
        const auto end = value.data() + value.size();
        const auto [pos, ec] = std::from_chars(value.data(), end, result);
        if (ec == std::errc{} && pos == end) return result;
    }
    throw std::runtime_error("invalid " + std::string(name));
}

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void write_row(std::ostream& out, const Row& row) {
    for (std::size_t i = 0; i < row.size(); ++i) {
        if (i) out << ',';
        const auto& field = row[i];
        if (field.find_first_of(",\"\r\n") == std::string::npos) {
            out << field;
            continue;
        }
        out << '"';
        for (char c : field) {
            if (c == '"') out << '"';
            out << c;
        }
        out << '"';
    }
    out << '\n';
}

struct History {
    Int start_no, start_time, price, initial, remaining;
    std::string side;
    Int filled = 0;
    Int cancelled = 0;
    bool repaired = false;
};

using Key = std::pair<std::string, Int>;
using Active = std::map<Key, History>;

void emit(std::ostream& out, const Key& key, const History& h, Int end_no = 0,
          Int end_time = 0) {
    const bool anomaly = end_no && end_time < h.start_time;
    std::string status = "open_at_end";
    if (end_no) {
        if (!h.cancelled) status = "filled";
        else status = h.filled ? "partially_filled_then_cancelled" : "cancelled";
    }
    write_row(out, {key.first, std::to_string(key.second), std::to_string(h.start_no),
                    end_no ? std::to_string(end_no) : "", h.side, std::to_string(h.price),
                    std::to_string(h.start_time), end_no ? std::to_string(end_time) : "",
                    end_no && !anomaly ? std::to_string(end_time - h.start_time) : "",
                    std::to_string(h.initial), std::to_string(h.filled),
                    std::to_string(h.cancelled), std::to_string(h.remaining), status,
                    h.repaired ? "1" : "0", anomaly ? "1" : "0"});
}

void aggregate(std::istream& input, std::ostream& histories, std::ostream& diagnostics) {
    Csv csv(input);
    try {
        require(csv.next(), "missing CSV header");
    } catch (const std::runtime_error& error) {
        throw std::runtime_error(std::string("header at line 1: ") + error.what());
    }
    const auto columns = csv.fields.size();
    std::map<std::string_view, std::size_t> index;
    for (const std::string_view name : {"line", "no", "seccode", "time_ns", "order_no", "side",
                                      "action", "price_ticks", "volume", "outcome", "flags",
                                      "applied_volume", "reason"}) {
        if (std::count(csv.fields.begin(), csv.fields.end(), name) != 1) {
            throw std::runtime_error("invalid CSV header at line 1: " + std::string(name));
        }
        index.emplace(name, std::find(csv.fields.begin(), csv.fields.end(), name) -
                            csv.fields.begin());
    }
    const auto get = [&](std::string_view name) -> const std::string& {
        return csv.fields.at(index.at(name));
    };
    histories << "seccode,order_no,start_no,end_no,side,price_ticks,start_time_ns,end_time_ns,"
                 "lifetime_ns,initial_volume,filled_volume,cancelled_volume,remaining_volume,"
                 "status,repaired,time_anomaly\n";
    diagnostics << "line,no,seccode,order_no,start_no,outcome,flags,reason,volume,applied_volume\n";

    Active active;
    Int previous_no = 0;
    for (;;) {
        std::uint64_t source_line = 0;
        try {
            if (!csv.next()) break;
            require(index.at("line") < csv.fields.size(), "missing line");
            source_line = integer<std::uint64_t>(get("line"), "line");
            require(source_line > 0, "invalid line");
            require(csv.fields.size() == columns, "wrong CSV column count");

            const auto& outcome = get("outcome");
            const auto applied = integer(get("applied_volume"), "applied_volume");
            const bool accepted = outcome == "pass" || outcome == "repair";
            const bool parse_error = outcome == "parse_error";
            require(accepted || parse_error || outcome == "reject" || outcome == "quarantine",
                    "unknown outcome");
            require(accepted ? applied > 0 : applied == 0, "invalid applied_volume for outcome");

            Int start_no = 0;
            if (parse_error) {
                require(!get("reason").empty(), "missing reason");
            } else {
                const auto no = integer(get("no"), "no");
                const auto order = integer(get("order_no"), "order_no");
                const auto time = integer(get("time_ns"), "time_ns");
                const auto price = integer(get("price_ticks"), "price_ticks");
                const auto action = integer(get("action"), "action");
                const auto& side = get("side");
                integer(get("volume"), "volume");
                require(no > previous_no, "NO must increase");
                require(order > 0 && !get("seccode").empty(), "invalid order key");
                require(time >= 0 && time < 86'400'000'000'000LL, "invalid time_ns");
                require(side == "B" || side == "S", "invalid side");
                require(price >= 0, "invalid price_ticks");
                require(action >= 0 && action <= 2, "unknown action");
                previous_no = no;

                Key key{get("seccode"), order};
                auto live = active.find(key);
                if (live != active.end()) start_no = live->second.start_no;
                if (accepted && action == 1) {
                    require(live == active.end(), "accepted add for a live order");
                    active.emplace(key, History{no, time, price, applied, applied, side,
                                                0, 0, outcome == "repair"});
                    start_no = no;
                } else if (accepted) {
                    require(live != active.end(), "accepted fill or cancel without a live order");
                    auto& h = live->second;
                    require(applied <= h.remaining, "applied_volume exceeds remaining volume");
                    require(action != 0 || applied == h.remaining, "cancel must remove entire remainder");
                    h.remaining -= applied;
                    (action == 0 ? h.cancelled : h.filled) += applied;
                    h.repaired |= outcome == "repair";
                    if (!h.remaining) {
                        emit(histories, key, h, no, time);
                        active.erase(live);
                    }
                }
            }
            if (outcome != "pass") {
                write_row(diagnostics, {get("line"), get("no"), get("seccode"), get("order_no"),
                          start_no ? std::to_string(start_no) : "", outcome, get("flags"),
                          get("reason"), get("volume"), get("applied_volume")});
            }
        } catch (const std::runtime_error& error) {
            // A syntax error later in a record can still leave a complete source line.
            if (!source_line && index.at("line") + 1 < csv.fields.size()) {
                const auto& field = get("line");
                auto end = field.data() + field.size();
                std::uint64_t parsed{};
                auto [pos, ec] = std::from_chars(field.data(), end, parsed);
                if (ec == std::errc{} && pos == end) source_line = parsed;
            }
            const auto location = source_line ? "line " + std::to_string(source_line)
                : "line unavailable (events.csv physical line " + std::to_string(csv.start) + ")";
            throw std::runtime_error(location + ": " + error.what());
        }
    }

    std::vector<const Active::value_type*> open;
    for (const auto& entry : active) open.push_back(&entry);
    std::sort(open.begin(), open.end(), [](const auto* a, const auto* b) {
        return a->second.start_no < b->second.start_no;
    });
    for (const auto* entry : open) emit(histories, entry->first, entry->second);
}

void publish(const fs::path& source, const fs::path& target) {
#ifdef __APPLE__
    const auto result = ::renamex_np(source.c_str(), target.c_str(), RENAME_EXCL);
#elif defined(__linux__)
    const auto result = ::syscall(SYS_renameat2, AT_FDCWD, source.c_str(), AT_FDCWD,
                                  target.c_str(), RENAME_NOREPLACE);
#else
#error "Atomic no-replace directory publication requires macOS or Linux"
#endif
    if (result != 0) {
        throw std::system_error(errno, std::generic_category(), "publish " + target.string());
    }
}

void run(const fs::path& input_path, fs::path output) {
    require(!output.empty(), "empty output path");
    while (output.has_parent_path() && output != output.parent_path() &&
           (output.filename().empty() || output.filename() == ".")) {
        output = output.parent_path();
    }
    require(!fs::exists(fs::symlink_status(output)), "output path already exists");
    std::ifstream input(input_path, std::ios::binary);
    require(input.is_open(), "cannot open events.csv");

    const auto parent = output.parent_path();
    if (!parent.empty()) fs::create_directories(parent);
    auto seed = std::chrono::steady_clock::now().time_since_epoch().count();
    fs::path stage;
    for (unsigned attempt = 0; attempt < 100; ++attempt) {
        stage = parent / (".olv-lifecycle.partial." + std::to_string(seed) + "." +
                          std::to_string(attempt));
        if (fs::create_directory(stage)) break;
        stage.clear();
    }
    require(!stage.empty(), "cannot create temporary directory");
    try {
        std::ofstream histories(stage / "order_lifecycles.csv", std::ios::binary);
        std::ofstream diagnostics(stage / "lifecycle_diagnostics.csv", std::ios::binary);
        histories.exceptions(std::ios::badbit | std::ios::failbit);
        diagnostics.exceptions(std::ios::badbit | std::ios::failbit);
        aggregate(input, histories, diagnostics);
        histories.close();
        diagnostics.close();
        publish(stage, output);
    } catch (...) {
        std::error_code ignored;
        fs::remove_all(stage, ignored);
        throw;
    }
}
}  // namespace
}  // namespace olv

int main(int argc, char** argv) {
    std::signal(SIGXFSZ, SIG_IGN);
    if (argc != 4 || std::string_view(argv[2]) != "--out") {
        std::cerr << "usage: olv_lifecycle EVENTS.csv --out NEW_DIR\n";
        return 2;
    }
    try {
        olv::run(argv[1], argv[3]);
    } catch (const std::exception& error) {
        std::cerr << "olv_lifecycle: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
