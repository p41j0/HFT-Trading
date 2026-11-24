// hft_compliance — audit-chain verifier + MiFID-style exports (roadmap #16)
//
//   hft_compliance --verify <compliance.csv>
//   hft_compliance <config.json> <compliance.csv> [out_dir]
//
// Exports:
//   rts_transactions.csv  (RTS 6/23-style trade report from entry fills)
//   best_execution.csv    (per-venue orders/fills/rejects, slippage, latency)
// Buyer/seller identifiers come from env MIFID_BUYER_ID / MIFID_SELLER_ID
// (default "UNKNOWN" — replace with LEIs in production).
#include "hft/compliance.hpp"
#include "hft/config.hpp"
#include "hft/types.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace hft;

namespace {

struct SendRow {
    std::uint32_t venue = 0;
    std::string symbol;
    char side = 'B';
    long long qty = 0;
    long long price = 0;
    std::string engine;
    bool entry = false;
};

struct VenueAgg {
    long long orders = 0, fills = 0, rejects = 0;
    double slip_points = 0.0;
    long long slip_n = 0;
    double latency_ms = 0.0;
    long long latency_n = 0;
};

std::vector<std::string> split_csv(const std::string& line) {
    std::vector<std::string> f;
    std::size_t start = 0;
    while (true) {
        const std::size_t c = line.find(',', start);
        if (c == std::string::npos) {
            f.push_back(line.substr(start));
            break;
        }
        f.push_back(line.substr(start, c - start));
        start = c + 1;
    }
    return f;
}

void iso_utc(long long ns, char* out, std::size_t n) {
    const std::time_t secs = static_cast<std::time_t>(ns / 1000000000LL);
    std::tm tmv{};
#ifdef _WIN32
    gmtime_s(&tmv, &secs);
#else
    gmtime_r(&secs, &tmv);
#endif
    std::snprintf(out, n, "%04d-%02d-%02dT%02d:%02d:%02d.%03lldZ",
                  tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour,
                  tmv.tm_min, tmv.tm_sec, ns / 1000000LL % 1000);
}

} // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc >= 3 && std::strcmp(argv[1], "--verify") == 0) {
        ComplianceLog log(argv[2]);
        std::string err;
        if (log.verify(&err)) {
            std::printf("CHAIN OK (%zu events)\n", log.lines());
            return 0;
        }
        std::printf("CHAIN FAILED: %s\n", err.c_str());
        return 1;
    }
    if (argc >= 4 && std::strcmp(argv[1], "--verify-anchor") == 0) {
        // argv[2] = anchor ledger, argv[3] = compliance CSV.
        const char* pub = std::getenv("HFT_ANCHOR_PUBLIC_KEY");
        ComplianceAnchor anchor(argv[2], pub != nullptr ? pub : "");
        std::string err;
        if (anchor.verify(argv[3], &err)) {
            std::printf("ANCHOR OK (%zu checkpoints)\n", anchor.checkpoints());
            return 0;
        }
        std::printf("ANCHOR FAILED: %s\n", err.c_str());
        return 1;
    }
    if (argc >= 3 && std::strcmp(argv[1], "--anchor-head") == 0) {
        // Off-host WORM export helper: print the latest checkpoint line.
        std::uint64_t count = 0;
        std::string chain, record, err;
        if (!ComplianceAnchor::head(argv[2], &count, &chain, &record, &err)) {
            std::printf("ANCHOR HEAD FAILED: %s\n", err.c_str());
            return 1;
        }
        std::printf("%llu|%s|%s\n",
                    static_cast<unsigned long long>(count), chain.c_str(),
                    record.c_str());
        return 0;
    }
    if (argc >= 4 && std::strcmp(argv[1], "--anchor-keygen") == 0) {
        std::string err;
        if (!ComplianceAnchor::generate_keypair(argv[2], argv[3], &err)) {
            std::printf("KEYGEN FAILED: %s\n", err.c_str());
            return 1;
        }
        std::printf("KEYGEN OK: private=%s public=%s\n", argv[2], argv[3]);
        return 0;
    }
    if (argc < 3) {
        std::printf("usage: hft_compliance --verify <csv>\n"
                    "       hft_compliance --verify-anchor <anchor> <csv>\n"
                    "       hft_compliance --anchor-head <anchor>\n"
                    "       hft_compliance --anchor-keygen <private.pem> <public.pem>\n"
                    "       hft_compliance <config.json> <csv> [out_dir]\n");
        return 2;
    }
    const AppConfig cfg = load_app_config(argv[1]);
    const std::string out_dir = argc > 3 ? argv[3] : "state/reports";
    std::filesystem::create_directories(out_dir);

    std::ifstream f(argv[2]);
    if (!f) {
        std::printf("cannot open %s\n", argv[2]);
        return 1;
    }
    std::map<long long, SendRow> sends; // order_id -> send
    std::map<std::uint32_t, VenueAgg> agg;
    std::vector<std::string> rts_rows;
    std::string line;

    const char* buyer = std::getenv("MIFID_BUYER_ID");
    const char* seller = std::getenv("MIFID_SELLER_ID");
    if (buyer == nullptr) buyer = "UNKNOWN";
    if (seller == nullptr) seller = "UNKNOWN";

    while (std::getline(f, line)) {
        if (line.empty() || line.rfind("ts_ns,", 0) == 0) continue;
        const auto c = split_csv(line);
        if (c.size() != 14) continue;
        const long long ts = std::strtoll(c[0].c_str(), nullptr, 10);
        const int kind = std::atoi(c[1].c_str());
        const long long oid = std::strtoll(c[2].c_str(), nullptr, 10);
        if (kind == 1) {
            SendRow r{};
            r.venue = static_cast<std::uint32_t>(std::atoi(c[8].c_str()));
            r.symbol = c[4];
            r.side = c[5].empty() ? 'B' : c[5][0];
            r.qty = std::strtoll(c[6].c_str(), nullptr, 10);
            r.price = std::strtoll(c[7].c_str(), nullptr, 10);
            r.engine = c[3];
            r.entry = c[9].rfind("SENT_ENTRY", 0) == 0;
            sends[oid] = r;
            agg[r.venue].orders++;
            continue;
        }
        if (kind != 2) continue;
        const auto it = sends.find(oid);
        if (it == sends.end()) continue;
        auto& a = agg[it->second.venue];
        if (c[9].rfind("FILLED", 0) == 0) {
            a.fills++;
            const long long lat = std::strtoll(c[11].c_str(), nullptr, 10);
            if (lat > 0) {
                a.latency_ms += static_cast<double>(lat) / 1e6;
                a.latency_n++;
            }
            const long long fill_px = std::strtoll(c[7].c_str(), nullptr, 10);
            const double point = lookup_num(cfg.raw, it->second.symbol + ".point", cfg.point);
            const Px point_px = static_cast<Px>(point * 1e8);
            if (point_px > 0 && fill_px > 0) {
                const double pts = it->second.side == 'B'
                    ? static_cast<double>(fill_px - it->second.price) / point_px
                    : static_cast<double>(it->second.price - fill_px) / point_px;
                a.slip_points += pts;
                a.slip_n++;
            }
            if (it->second.entry && std::strtoll(c[6].c_str(), nullptr, 10) > 0) {
                char iso[64];
                iso_utc(ts, iso, sizeof(iso));
                char row[512];
                std::snprintf(row, sizeof(row),
                              "%s,EA:%u,%s,%s,%.2f,%.8f,FILLED,%s,%s,%s\n", iso,
                              it->second.venue, it->second.symbol.c_str(),
                              it->second.side == 'B' ? "BUY" : "SELL",
                              static_cast<double>(std::strtoll(c[6].c_str(), nullptr, 10)) / 100.0,
                              static_cast<double>(fill_px) / 1e8, buyer, seller,
                              it->second.engine.c_str());
                rts_rows.push_back(row);
            }
        } else if (c[9].rfind("REJECTED", 0) == 0) {
            a.rejects++;
        }
    }

    const std::string rts = out_dir + "/rts_transactions.csv";
    const std::string bex = out_dir + "/best_execution.csv";
    std::FILE* fr = std::fopen(rts.c_str(), "w");
    if (fr) {
        std::fprintf(fr, "trade_date_time_utc,venue,instrument,side,quantity_lots,"
                         "trade_price,trade_conditions,buyer_id,seller_id,strategy\n");
        for (const auto& r : rts_rows) std::fputs(r.c_str(), fr);
        std::fclose(fr);
    }
    std::FILE* fb = std::fopen(bex.c_str(), "w");
    if (fb) {
        std::fprintf(fb, "venue,orders,fills,rejects,avg_slippage_points,avg_latency_ms\n");
        for (const auto& [vid, a] : agg)
            std::fprintf(fb, "EA:%u,%lld,%lld,%lld,%.3f,%.1f\n", vid, a.orders,
                         a.fills, a.rejects,
                         a.slip_n ? a.slip_points / static_cast<double>(a.slip_n) : 0.0,
                         a.latency_n ? a.latency_ms / static_cast<double>(a.latency_n) : 0.0);
        std::fclose(fb);
    }
    std::printf("compliance: %zu trade rows -> %s\n", rts_rows.size(), rts.c_str());
    std::printf("compliance: best-execution -> %s\n", bex.c_str());
    return 0;
}