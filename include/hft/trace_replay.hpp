#pragma once
// S21 backtester replay inputs.
//
// Two binary tick formats are accepted:
//   TFW1 / TFWE  TickWriter archives (16/32-byte header, 64-byte records)
//   HFTTICK1     S20 TraceRecorder per-provider traces (16-byte header)
//
// TFWE archives are encrypted and intentionally rejected here: the
// backtester never holds the tick key. Decrypt/export them with hft_read_tfx
// first.
//
// A path may be one file or a directory. A directory is scanned
// non-recursively for *.tfx and *.ticks in deterministic name order.
//
// Merge rule: when any HFTTICK1 provider trace is part of the input the
// records are stably sorted by receive timestamp, because provider traces
// are independent files that share the same host receive clock. Pure TFW1
// input keeps the historical append-in-argument-order semantics (sessions).
#include "tick_writer.hpp"
#include "types.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace hft {

enum class TickFileKind : std::uint8_t { Unknown = 0, Tfx = 1, Trace = 2 };

inline const char* tick_file_kind_name(TickFileKind kind) noexcept {
    switch (kind) {
        case TickFileKind::Tfx: return "TFW1";
        case TickFileKind::Trace: return "HFTTICK1";
        default: return "unknown";
    }
}

struct TickFileInfo {
    TickFileKind  kind = TickFileKind::Unknown;
    std::uint32_t version = 0;
    std::uint64_t start_ns = 0;
    std::uint32_t venue_id = 0;
    std::uint64_t records = 0;            // records loaded into TickData
    std::uint64_t available_records = 0;  // complete records in the file
    bool          truncated_tail = false;
};

struct TickSource {
    std::string  path;
    TickFileInfo info;
};

inline bool tick_record_to_data(const TickRecord& r, TickData& t) noexcept {
    t = TickData{};
    t.receive_ts_ns  = static_cast<Nanos>(r.receive_ns);
    t.exchange_ts_ns = static_cast<Nanos>(r.exchange_ns);
    t.venue_id       = r.venue_id;
    std::memcpy(t.symbol, r.symbol, sizeof(t.symbol));
    t.symbol[sizeof(t.symbol) - 1] = '\0';
    t.bid       = r.bid;
    t.ask       = r.ask;
    t.bid_size  = r.bid_size;
    t.ask_size  = r.ask_size;
    return t.venue_id != 0 && t.symbol[0] != '\0';
}

inline bool discover_tick_inputs(const std::string& path,
                                 std::vector<std::string>& files,
                                 std::string* error) {
    files.clear();
    std::error_code ec;
    const std::filesystem::path p(path);
    if (std::filesystem::is_regular_file(p, ec)) {
        files.push_back(p.string());
        return true;
    }
    if (!std::filesystem::is_directory(p, ec)) {
        if (error != nullptr)
            *error = ec ? ("cannot stat " + path + ": " + ec.message())
                        : ("no such file or directory: " + path);
        return false;
    }
    std::error_code scan_ec;
    const std::filesystem::directory_iterator it(
        p,
        std::filesystem::directory_options::skip_permission_denied,
        scan_ec);
    if (scan_ec) {
        if (error != nullptr)
            *error = "cannot scan " + path + ": " + scan_ec.message();
        return false;
    }
    for (const auto& entry : it) {
        std::error_code file_ec;
        if (!entry.is_regular_file(file_ec) || file_ec) continue;
        std::string ext = entry.path().extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (ext == ".tfx" || ext == ".ticks")
            files.push_back(entry.path().string());
    }
    std::sort(files.begin(), files.end());
    return true;
}

inline bool read_tick_file(const std::string& path,
                           std::vector<TickData>& out,
                           TickFileInfo* info,
                           std::size_t limit,
                           std::string* error) {
    if (info != nullptr) *info = TickFileInfo{};
    std::error_code size_ec;
    const std::uint64_t file_size =
        std::filesystem::file_size(std::filesystem::path(path), size_ec);
    if (size_ec) {
        if (error != nullptr) *error = "cannot stat " + path + ": " + size_ec.message();
        return false;
    }
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (f == nullptr) {
        if (error != nullptr) *error = "cannot open " + path;
        return false;
    }

    unsigned char head[8] = {};
    const std::size_t got = std::fread(head, 1, sizeof(head), f);
    TickFileKind kind = TickFileKind::Unknown;
    std::uint32_t version = 0;
    std::uint64_t start_ns = 0;
    std::uint32_t venue_id = 0;
    bool ok = false;

    if (got == sizeof(head) && std::memcmp(head, "TFW1", 4) == 0) {
        std::uint64_t tail_start = 0;
        if (std::fread(&tail_start, sizeof(tail_start), 1, f) == 1) {
            kind = TickFileKind::Tfx;
            std::memcpy(&version, head + 4, sizeof(version));
            start_ns = tail_start;
            ok = true;
        }
    } else if (got == sizeof(head) && std::memcmp(head, "HFTTICK1", 8) == 0) {
        std::uint32_t trace_version = 0;
        std::uint32_t trace_venue = 0;
        if (std::fread(&trace_version, sizeof(trace_version), 1, f) == 1 &&
            std::fread(&trace_venue, sizeof(trace_venue), 1, f) == 1) {
            kind = TickFileKind::Trace;
            version = trace_version;
            venue_id = trace_venue;
            ok = true;
        }
    } else if (got >= 4 && std::memcmp(head, "TFWE", 4) == 0) {
        std::fclose(f);
        if (error != nullptr)
            *error = "encrypted tick archive " + path +
                     " (TFWE) is not readable here; decrypt with hft_read_tfx first";
        return false;
    }

    if (!ok) {
        std::fclose(f);
        if (error != nullptr)
            *error = "unrecognized tick header in " + path +
                     " (expected TFW1 or HFTTICK1)";
        return false;
    }
    if (kind == TickFileKind::Tfx && version != 1) {
        std::fclose(f);
        if (error != nullptr)
            *error = "unsupported TFW1 version " + std::to_string(version) + " in " + path;
        return false;
    }
    if (kind == TickFileKind::Trace && version != 1) {
        std::fclose(f);
        if (error != nullptr)
            *error = "unsupported HFTTICK1 version " + std::to_string(version) + " in " + path;
        return false;
    }
    const std::uint64_t header_bytes = 16;
    if (file_size < header_bytes) {
        std::fclose(f);
        if (error != nullptr) *error = "truncated header in " + path;
        return false;
    }
    const std::uint64_t payload = file_size - header_bytes;
    const std::uint64_t complete = payload / sizeof(TickRecord);
    const std::uint64_t partial  = payload % sizeof(TickRecord);

    if (info != nullptr) {
        info->kind = kind;
        info->version = version;
        info->start_ns = start_ns;
        info->venue_id = venue_id;
        info->available_records = complete;
        info->truncated_tail = partial != 0;
    }

    std::uint64_t want = complete;
    if (limit != 0 && want > static_cast<std::uint64_t>(limit))
        want = static_cast<std::uint64_t>(limit);

    TickRecord rec{};
    std::uint64_t read_records = 0;
    std::uint64_t good_records = 0;
    while (read_records < want && std::fread(&rec, sizeof(rec), 1, f) == 1) {
        ++read_records;
        TickData t{};
        if (!tick_record_to_data(rec, t)) continue;
        out.push_back(t);
        ++good_records;
    }
    std::fclose(f);
    if (info != nullptr) info->records = good_records;
    if (read_records < want) {
        if (error != nullptr) *error = "short read in " + path;
        return false;
    }
    return true;
}

inline bool load_tick_sources(const std::vector<std::string>& paths,
                              std::vector<TickData>& ticks,
                              std::vector<TickSource>& sources,
                              std::string* error,
                              std::size_t limit_per_file = 0) {
    ticks.clear();
    sources.clear();
    if (error != nullptr) error->clear();
    bool any_trace = false;
    for (const std::string& path : paths) {
        std::vector<std::string> files;
        std::string discover_error;
        if (!discover_tick_inputs(path, files, &discover_error)) {
            if (error != nullptr) *error = discover_error;
            return false;
        }
        if (files.empty()) {
            if (error != nullptr)
                *error = "no .tfx/.ticks files under " + path;
            return false;
        }
        for (const std::string& file : files) {
            TickFileInfo info{};
            std::vector<TickData> records;
            std::string read_error;
            if (!read_tick_file(file, records, &info, limit_per_file, &read_error)) {
                if (error != nullptr) *error = read_error;
                return false;
            }
            if (info.kind == TickFileKind::Trace) any_trace = true;
            sources.push_back(TickSource{file, info});
            ticks.insert(ticks.end(), records.begin(), records.end());
        }
    }
    if (ticks.empty()) {
        if (error != nullptr) *error = "tick input is empty";
        return false;
    }
    if (any_trace) {
        std::stable_sort(ticks.begin(), ticks.end(),
                         [](const TickData& a, const TickData& b) {
                             return a.receive_ts_ns < b.receive_ts_ns;
                         });
    }
    return true;
}

} // namespace hft
