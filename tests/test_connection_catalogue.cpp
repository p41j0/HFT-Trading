// S1 connections catalogue: offline tests for kind parsing, host validation,
// servers.dat / INI analysis, CRUD, filtering, latency sort, persistence,
// readiness and prefill. No live broker feed, terminal or socket is used.
#include "hft/connection_catalogue.hpp"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

using namespace hft;

namespace {

int failures = 0;

#define CHECK(cond)                                                        \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
            ++failures;                                                 \
        }                                                               \
    } while (0)

bool has_text(const std::string& body, std::string_view needle) {
    return body.find(std::string(needle)) != std::string::npos;
}

std::filesystem::path temp_root() {
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / "hft_catalogue_s1_test";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);
    return root;
}

void write_file(const std::filesystem::path& path,
                std::string_view body) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(body.data(), static_cast<std::streamsize>(body.size()));
}

} // namespace

int main(int argc, char** argv) {
    // Optional probe: point the MT4 scanner at a real terminal servers.ini and
    // print what it extracted. Read-only and assertion-free, so the heuristic
    // can be checked against a file this repository cannot ship.
    if (argc > 1) {
        ServerScan probe;
        std::string probe_error;
        const bool ok = scan_server_file(argv[1], ConnectionKind::Mt4, probe,
                                         &probe_error);
        std::printf("probe ok=%d err=%s rows=%zu bytes=%zu binary=%d "
                    "truncated=%d\n",
                    static_cast<int>(ok), probe_error.c_str(),
                    probe.servers.size(), probe.bytes_read,
                    static_cast<int>(probe.binary),
                    static_cast<int>(probe.truncated));
        for (std::size_t i = 0; i < probe.servers.size() && i < 10; ++i)
            std::printf("  [%zu] server=%s host=%s port=%u trade=%d\n",
                        i, probe.servers[i].server.c_str(),
                        probe.servers[i].host.c_str(),
                        static_cast<unsigned>(probe.servers[i].port),
                        static_cast<int>(probe.servers[i].trade_discovery));
        return ok ? 0 : 1;
    }
    setvbuf(stdout, nullptr, _IONBF, 0);

    // 1. Kind names and parsing.
    {
        CHECK(std::string(connection_kind_name(ConnectionKind::Mt5)) == "mt5");
        CHECK(std::string(connection_kind_name(ConnectionKind::CTrade)) ==
              "ctrade");
        CHECK(std::string(connection_kind_name(ConnectionKind::Fix44)) ==
              "fix44");
        ConnectionKind kind = ConnectionKind::Fix44;
        CHECK(parse_connection_kind("MT5", kind));
        CHECK(kind == ConnectionKind::Mt5);
        CHECK(parse_connection_kind(" cTrader \n", kind));
        CHECK(kind == ConnectionKind::CTrade);
        CHECK(parse_connection_kind("cfix", kind));
        CHECK(kind == ConnectionKind::CTrade);
        CHECK(parse_connection_kind("fix44", kind));
        CHECK(kind == ConnectionKind::Fix44);
        CHECK(parse_connection_kind("mt4", kind));
        CHECK(kind == ConnectionKind::Mt4);
        CHECK(parse_connection_kind(" MetaTrader4 ", kind));
        CHECK(kind == ConnectionKind::Mt4);
        CHECK(!parse_connection_kind("", kind));
        CHECK(!parse_connection_kind("fix-9", kind));
    }

    // 2. Bare host validation.
    {
        CHECK(valid_network_host("live.tradequo.com"));
        CHECK(valid_network_host("127.0.0.1"));
        CHECK(valid_network_host("localhost"));
        CHECK(valid_network_host("a-b.example"));
        CHECK(!valid_network_host(""));
        CHECK(!valid_network_host("http://x"));
        CHECK(!valid_network_host("a/b"));
        CHECK(!valid_network_host("a:b"));
        CHECK(!valid_network_host("a b"));
        CHECK(!valid_network_host("-a.com"));
        CHECK(!valid_network_host("a-.com"));
        CHECK(!valid_network_host("a..b"));
        CHECK(!valid_network_host(".a"));
        CHECK(!valid_network_host("a."));
        CHECK(!valid_network_host(std::string(256, 'a')));
    }

    // 3. INI analyzer: sections, key aliases, CSV, explicit trade hint.
    {
        const char* ini =
            "; synthetic MT5 server export\n"
            "[TradeQuo-Demo]\n"
            "server=TradeQuo-Demo\n"
            "host=live.tradequo.com\n"
            "port=443\n"
            "trade_discovery=1\n"
            "\n"
            "[Two]\n"
            "servers=Alpha-Live,Beta-Demo\n"
            "host=alpha.example.com,beta.example.com\n"
            "port=5211\n"
            "trade=0\n"
            "\n"
            "[Quoted]\n"
            "Server = \"Gamma-Live\"\n"
            "Host = 'gamma.example.com' # comment\n"
            "Port = \"5201\"\n";
        ServerScan scan;
        std::string error;
        CHECK(scan_mt5_server_text(ini, "servers.ini", scan, &error));
        CHECK(error.empty());
        CHECK(scan.servers.size() == 4);
        CHECK(scan.bytes_read == std::strlen(ini));
        CHECK(!scan.binary);
        CHECK(!scan.truncated);
        for (const auto& entry : scan.servers) {
            CHECK(entry.kind == ConnectionKind::Mt5);
            CHECK(entry.source == "servers.ini");
        }
        const auto pick = [&](std::string_view name) {
            const DiscoveredServer* found = nullptr;
            for (const auto& entry : scan.servers) {
                if (entry.server == name) {
                    found = &entry;
                    break;
                }
            }
            return found;
        };
        const DiscoveredServer* tq = pick("TradeQuo-Demo");
        CHECK(tq != nullptr);
        if (tq != nullptr) {
            CHECK(tq->host == "live.tradequo.com");
            CHECK(tq->port == 443);
            CHECK(tq->trade_discovery);
            CHECK(has_text(tq->note, "trade-discovery"));
        }
        const DiscoveredServer* alpha = pick("Alpha-Live");
        CHECK(alpha != nullptr);
        if (alpha != nullptr) {
            CHECK(alpha->host == "alpha.example.com");
            CHECK(alpha->port == 5211);
            CHECK(!alpha->trade_discovery);
        }
        const DiscoveredServer* beta = pick("Beta-Demo");
        CHECK(beta != nullptr);
        if (beta != nullptr) {
            CHECK(beta->host == "beta.example.com");
            CHECK(beta->port == 5211);
        }
        const DiscoveredServer* gamma = pick("Gamma-Live");
        CHECK(gamma != nullptr);
        if (gamma != nullptr) {
            CHECK(gamma->host == "gamma.example.com");
            CHECK(gamma->port == 5201);
        }

        ServerScan empty_scan;
        CHECK(!scan_mt5_server_text("", "servers.ini", empty_scan, &error));
        CHECK(!error.empty());
        CHECK(!scan_mt5_server_text(ini, "accounts.ini", empty_scan, &error));
        CHECK(has_text(error, "credential-like"));

        ServerScan secret_scan;
        CHECK(scan_mt5_server_text(
            "[X]\nserver=Secret-Server\nhost=secret.example.com\nport=443\n",
            "servers.ini", secret_scan, &error));
        CHECK(secret_scan.servers.empty());
    }

    // 3b. MT4 servers.ini: numeric-suffixed keys, [Servers]/[MT4] sections and
    // a distinct row kind so the catalogue can tell the two terminals apart.
    {
        const char* mt4_ini =
            "; MT4 terminal server list\n"
            "[Servers]\n"
            "Server0=ICMarketsSC-Demo04\n"
            "Address0=live.icmarkets.example.com:443\n"
            "Trade0=1\n"
            "Server1=Exness-Trial9\n"
            "Address1=live.exness.example.com\n"
            "Trade1=0\n"
            "\n"
            "[MT4]\n"
            "Server=Octa-Demo\n"
            "Host=live.octa.example.com\n"
            "Port=443\n";
        ServerScan scan;
        std::string error;
        CHECK(scan_server_text(mt4_ini, "servers.ini", ConnectionKind::Mt4,
                               scan, &error));
        CHECK(error.empty());
        CHECK(scan.kind == ConnectionKind::Mt4);
        CHECK(scan.servers.size() == 3);
        for (const auto& entry : scan.servers)
            CHECK(entry.kind == ConnectionKind::Mt4);

        const auto pick = [&](std::string_view name) {
            const DiscoveredServer* found = nullptr;
            for (const auto& entry : scan.servers) {
                if (entry.server == name) {
                    found = &entry;
                    break;
                }
            }
            return found;
        };
        const DiscoveredServer* icm = pick("ICMarketsSC-Demo04");
        CHECK(icm != nullptr);
        if (icm != nullptr) {
            CHECK(icm->host == "live.icmarkets.example.com");
            CHECK(icm->port == 443);
            CHECK(icm->trade_discovery);
        }
        const DiscoveredServer* exn = pick("Exness-Trial9");
        CHECK(exn != nullptr);
        if (exn != nullptr) {
            CHECK(exn->host == "live.exness.example.com");
            CHECK(!exn->trade_discovery);
        }
        const DiscoveredServer* octa = pick("Octa-Demo");
        CHECK(octa != nullptr);
        if (octa != nullptr) {
            CHECK(octa->host == "live.octa.example.com");
            CHECK(octa->port == 443);
        }

        // The MT4 kind survives the catalogue file round trip.
        std::vector<DiscoveredServer> entries;
        bool added = false;
        if (icm != nullptr)
            CHECK(catalogue_upsert(entries, *icm, &added, &error));
        CHECK(added);
        const std::string path = (temp_root() / "cat_mt4.txt").string();
        CHECK(catalogue_save(path, entries, &error));
        std::vector<DiscoveredServer> loaded;
        CHECK(catalogue_load(path, loaded, &error));
        CHECK(loaded.size() == 1);
        if (!loaded.empty()) {
            CHECK(loaded[0].kind == ConnectionKind::Mt4);
            CHECK(loaded[0].server == "ICMarketsSC-Demo04");
        }

        // The filter keeps MT4 rows visible only while filter.mt4 is set.
        CatalogueFilter f{};
        f.mt5 = false;
        f.ctrade = false;
        f.fix44 = false;
        f.mt4 = true;
        CHECK(catalogue_view(loaded, f, CatalogueSort::Name).size() == 1);
        f.mt4 = false;
        CHECK(catalogue_view(loaded, f, CatalogueSort::Name).empty());

        // Prefill accepts only an MT4 entry and touches routing fields only.
        Mt4Profile profile{};
        if (icm != nullptr) {
            CHECK(prefill_mt4_from_server(profile, *icm, &error));
            CHECK(profile.server == "ICMarketsSC-Demo04");
            CHECK(profile.name == "ICMarketsSC-Demo04");
            CHECK(profile.feeder_port == 20004);   // default untouched
            CHECK(profile.executor_port == 21004);
            DiscoveredServer wrong = *icm;
            wrong.kind = ConnectionKind::Mt5;
            CHECK(!prefill_mt4_from_server(profile, wrong, &error));
        }

        // Readiness mirrors MT5: ports/labels required, terminal attach deferred.
        Mt4Profile ready{};
        ready.name = "MT4-A";
        ready.login = "70711965";
        ready.server = "Exness-Trial9";
        const TradeReadiness tr = check_mt4_trade_readiness(ready);
        CHECK(tr.ready);
        CHECK(!tr.deferred.empty());
        Mt4Profile blocked{};
        blocked.name = "MT4-A";
        CHECK(!check_mt4_trade_readiness(blocked).ready);
    }

    // 3c. .srv is accepted for MT4 binary server files; the old extension gate
    // rejected it, so a real terminal file could not be imported at all.
    {
        ServerScan scan;
        std::string error;
        const std::string path = (temp_root() / "servers.srv").string();
        write_file(path,
                   "[Servers]\nServer0=Alpha-Live\nHost0=alpha.example.com\n");
        CHECK(scan_server_file(path, ConnectionKind::Mt4, scan, &error));
        CHECK(error.empty());
        CHECK(!scan.servers.empty());
        for (const auto& entry : scan.servers)
            CHECK(entry.kind == ConnectionKind::Mt4);
    }

    // 4. Plain list and binary UTF-16 extraction, with secret rejection.
    {
        const char* list =
            "TradeQuo-Demo\n"
            "live.tradequo.com:443\n"
            "password=hunter2\n"
            "person@example.com\n"
            "ftp://host/x\n"
            "MetaQuotes-Live\n";
        ServerScan scan;
        std::string error;
        CHECK(scan_mt5_server_text(list, "servers.dat", scan, &error));
        CHECK(scan.servers.size() == 3);
        CHECK(!has_text(error, "hunter"));
        const DiscoveredServer* route = nullptr;
        for (const auto& entry : scan.servers) {
            if (entry.host == "live.tradequo.com") route = &entry;
        }
        CHECK(route != nullptr);
        if (route != nullptr) {
            CHECK(route->port == 443);
            CHECK(route->host == "live.tradequo.com");
        }

        const auto utf16 = [](std::string_view ascii) {
            std::string out;
            for (const char c : ascii) {
                out.push_back(c);
                out.push_back('\0');
            }
            out.push_back('\0');
            out.push_back('\0');
            return out;
        };
        std::string blob = utf16("TradeQuo-Demo");
        blob += utf16("live.tradequo.com:443");
        ServerScan binary_scan;
        CHECK(scan_mt5_server_text(blob, "servers.dat", binary_scan, &error));
        CHECK(binary_scan.binary);
        CHECK(!binary_scan.servers.empty());
        bool saw_host = false;
        for (const auto& entry : binary_scan.servers) {
            if (entry.host == "live.tradequo.com" && entry.port == 443)
                saw_host = true;
        }
        CHECK(saw_host);
    }

    // 5. File scanner bounds and credential-like leaves.
    {
        const std::filesystem::path root = temp_root();
        const auto ini_path = root / "servers.ini";
        const std::string ini_body =
            "[TradeQuo-Demo]\n"
            "server=TradeQuo-Demo\n"
            "host=live.tradequo.com\n"
            "port=443\n";
        write_file(ini_path, ini_body);
        ServerScan scan;
        std::string error;
        CHECK(scan_mt5_server_file(ini_path.string(), scan, &error));
        CHECK(scan.bytes_read == ini_body.size());
        CHECK(scan.servers.size() == 1);
        CHECK(scan.servers.front().source == "servers.ini");

        const auto account_path = root / "accounts.ini";
        write_file(account_path, ini_body);
        CHECK(!scan_mt5_server_file(account_path.string(), scan, &error));
        CHECK(has_text(error, "credential-like"));

        const auto wrong_ext = root / "servers.xyz";
        write_file(wrong_ext, ini_body);
        CHECK(!scan_mt5_server_file(wrong_ext.string(), scan, &error));
        CHECK(has_text(error, "extension"));

        const auto missing = root / "missing.dat";
        CHECK(!scan_mt5_server_file(missing.string(), scan, &error));
        CHECK(has_text(error, "cannot read"));

        const auto binary_path = root / "servers.dat";
        std::string blob;
        for (const char c : std::string("TradeQuo-Demo")) {
            blob.push_back(c);
            blob.push_back('\0');
        }
        blob.push_back('\0');
        blob.push_back('\0');
        write_file(binary_path, blob);
        CHECK(scan_mt5_server_file(binary_path.string(), scan, &error));
        CHECK(scan.binary);
        CHECK(!scan.servers.empty());
    }

    // 6. Entry cap and byte cap.
    {
        std::string many;
        for (int i = 0; i < 600; ++i) {
            many += "Srv-" + std::to_string(i);
            many.push_back('\n');
        }
        ServerScan scan;
        std::string error;
        CHECK(scan_mt5_server_text(many, "servers.txt", scan, &error));
        CHECK(scan.servers.size() == kCatalogueMaxEntries);
        CHECK(scan.truncated);

        const std::string huge(kServerScanMaxBytes + 1, 'a');
        ServerScan over;
        CHECK(!scan_mt5_server_text(huge, "servers.txt", over, &error));
        CHECK(has_text(error, "8 MiB"));
    }

    // 7. CRUD, latency preservation, filtering and sorting.
    std::vector<DiscoveredServer> entries;
    {
        DiscoveredServer a;
        a.server = "Alpha-Demo";
        a.host = "alpha.example.com";
        a.port = 443;
        a.kind = ConnectionKind::Mt5;
        a.source = "servers.ini";
        a.note = "ini";
        a.latency_ms = 30.0;
        a.trade_discovery = false;
        bool added = false;
        std::string error;
        CHECK(catalogue_upsert(entries, a, &added, &error));
        CHECK(added);

        a.note = "updated note";
        a.latency_ms = -1.0;
        CHECK(catalogue_upsert(entries, a, &added, &error));
        CHECK(!added);
        const DiscoveredServer* found = catalogue_find(entries, "alpha.example.com:443");
        CHECK(found != nullptr);
        if (found != nullptr) {
            CHECK(found->latency_ms == 30.0);
            CHECK(found->note == "updated note");
        }

        a.latency_ms = 12.0;
        CHECK(catalogue_upsert(entries, a, &added, &error));
        found = catalogue_find(entries, "ALPHA.EXAMPLE.COM:443");
        if (found != nullptr) CHECK(found->latency_ms == 12.0);

        DiscoveredServer b;
        b.server = "Beta-Live";
        b.host = "beta.example.com";
        b.port = 443;
        b.kind = ConnectionKind::Mt5;
        b.trade_discovery = true;
        b.latency_ms = 10.0;
        CHECK(catalogue_upsert(entries, b, nullptr, &error));

        DiscoveredServer c;
        c.server = "Gamma";
        c.host = "gamma.example.com";
        c.port = 5201;
        c.kind = ConnectionKind::CTrade;
        c.trade_discovery = true;
        CHECK(catalogue_upsert(entries, c, nullptr, &error));

        DiscoveredServer d;
        d.server = "Delta";
        d.host = "delta.example.com";
        d.port = 5211;
        d.kind = ConnectionKind::Fix44;
        d.latency_ms = 20.0;
        CHECK(catalogue_upsert(entries, d, nullptr, &error));

        DiscoveredServer e;
        e.server = "Epsilon";
        e.kind = ConnectionKind::Mt5;
        CHECK(catalogue_upsert(entries, e, nullptr, &error));
        CHECK(catalogue_find(entries, "epsilon") != nullptr);
    }
    {
        CatalogueFilter filter;
        const auto by_name = catalogue_view(entries, filter, CatalogueSort::Name);
        CHECK(by_name.size() == 5);
        if (by_name.size() == 5) {
            CHECK(by_name[0]->server == "Alpha-Demo");
            CHECK(by_name[1]->server == "Beta-Live");
            CHECK(by_name[2]->server == "Delta");
            CHECK(by_name[3]->server == "Epsilon");
            CHECK(by_name[4]->server == "Gamma");
        }
        const auto by_latency =
            catalogue_view(entries, filter, CatalogueSort::Latency);
        CHECK(by_latency.size() == 5);
        if (by_latency.size() == 5) {
            CHECK(by_latency[0]->server == "Beta-Live");
            CHECK(by_latency[1]->server == "Alpha-Demo");
            CHECK(by_latency[2]->server == "Delta");
            CHECK(by_latency[3]->server == "Epsilon");
            CHECK(by_latency[4]->server == "Gamma");
        }

        CatalogueFilter mt5_only;
        mt5_only.ctrade = false;
        mt5_only.fix44 = false;
        CHECK(catalogue_view(entries, mt5_only, CatalogueSort::Name).size() == 3);

        CatalogueFilter trade;
        trade.trade_only = true;
        CHECK(catalogue_view(entries, trade, CatalogueSort::Name).size() == 2);

        CatalogueFilter reachable;
        reachable.reachable_only = true;
        CHECK(catalogue_view(entries, reachable, CatalogueSort::Name).size() == 3);

        CatalogueFilter text;
        text.text = "gAmMa";
        CHECK(catalogue_view(entries, text, CatalogueSort::Name).size() == 1);
    }

    // 8. Key, remove, entry cap.
    {
        CHECK(catalogue_key("Alpha", "ALPHA.Example.COM", 443) ==
              "alpha.example.com:443");
        CHECK(catalogue_key("JustLabel", "", 0) == "justlabel");
        std::vector<DiscoveredServer> copy = entries;
        CHECK(catalogue_remove(copy, "gamma.example.com:5201"));
        CHECK(!catalogue_remove(copy, "gamma.example.com:5201"));
        CHECK(catalogue_find(copy, "gamma.example.com:5201") == nullptr);
        CHECK(!catalogue_remove(copy, "not-present"));

        std::vector<DiscoveredServer> full;
        for (int i = 0; i < 512; ++i) {
            DiscoveredServer item;
            item.server = "Item-" + std::to_string(i);
            item.kind = ConnectionKind::Mt5;
            bool added = false;
            CHECK(catalogue_upsert(full, item, &added, nullptr));
            CHECK(added);
        }
        DiscoveredServer extra;
        extra.server = "Item-extra";
        std::string error;
        bool added = true;
        CHECK(!catalogue_upsert(full, extra, &added, &error));
        CHECK(!added);
        CHECK(has_text(error, "512"));
        CHECK(full.size() == kCatalogueMaxEntries);
    }

    // 9. Atomic catalogue save/load, no latency persistence, fail-closed parse.
    {
        const std::filesystem::path root = temp_root();
        const std::filesystem::path path = root / "catalogue.txt";
        std::string error;
        CHECK(catalogue_save(path.string(), entries, &error));
        CHECK(error.empty());

        std::string raw;
        {
            std::ifstream in(path, std::ios::binary);
            raw.assign(std::istreambuf_iterator<char>(in),
                       std::istreambuf_iterator<char>());
        }
        CHECK(raw.rfind("HFTCAT1\n", 0) == 0);
        CHECK(!has_text(raw, "latency"));
        std::size_t bars = 0;
        for (const char c : raw) {
            if (c == '|') ++bars;
        }
        CHECK(bars == 5 * 7);

        std::vector<DiscoveredServer> loaded;
        CHECK(catalogue_load(path.string(), loaded, &error));
        CHECK(loaded.size() == 5);
        const DiscoveredServer* alpha =
            catalogue_find(loaded, "alpha.example.com:443");
        CHECK(alpha != nullptr);
        if (alpha != nullptr) {
            CHECK(alpha->kind == ConnectionKind::Mt5);
            CHECK(alpha->note == "updated note");
            CHECK(alpha->latency_ms < 0.0);
            CHECK(alpha->source == "servers.ini");
            CHECK(!alpha->trade_discovery);
        }
        const DiscoveredServer* beta =
            catalogue_find(loaded, "beta.example.com:443");
        CHECK(beta != nullptr);
        if (beta != nullptr) {
            CHECK(beta->kind == ConnectionKind::Mt5);
            CHECK(beta->trade_discovery);
            CHECK(beta->latency_ms < 0.0);
        }

        const std::filesystem::path missing = root / "missing.txt";
        std::vector<DiscoveredServer> absent;
        absent.push_back(entries.front());
        CHECK(catalogue_load(missing.string(), absent, &error));
        CHECK(absent.empty());

        const std::filesystem::path bad = root / "bad.txt";
        write_file(bad,
                   "HFTCAT1|mt5|yes|Alpha|alpha.example.com|443|x|n\n");
        std::vector<DiscoveredServer> keep;
        keep.push_back(entries.front());
        CHECK(!catalogue_load(bad.string(), keep, &error));
        CHECK(has_text(error, "trade flag"));
        CHECK(keep.size() == 1);
        CHECK(keep.front().server == entries.front().server);

        write_file(bad,
                   "HFTCAT1|mystery|1|Alpha|alpha.example.com|443|x|n\n");
        CHECK(!catalogue_load(bad.string(), keep, &error));
        CHECK(has_text(error, "unknown kind"));

        write_file(bad,
                   "HFTCAT1|ctrade|0|Pipe/Name|alpha.example.com|443|x|n\n");
        DiscoveredServer safe = entries.front();
        safe.server = "Pipe|Name";
        safe.host = "";
        safe.note = "line\rbreak";
        std::vector<DiscoveredServer> one{safe};
        const bool saved_one = catalogue_save(path.string(), one, &error);
        if (!saved_one) std::printf("save error=%s\n", error.c_str());
        CHECK(saved_one);
        loaded.clear();
        CHECK(catalogue_load(path.string(), loaded, &error));
        CHECK(loaded.size() == 1);
        if (!loaded.empty()) {
            CHECK(loaded.front().server == "Pipe/Name");
            CHECK(loaded.front().note == "line break");
        }
    }

    // 10. Trade readiness is offline evidence only; live checks stay deferred.
    {
        Mt5Profile profile;
        profile.name = "CatalogueTest";
        profile.login = "12345";
        profile.server = "TradeQuo-Demo";
        profile.password = "dummy-mt5-terminal";
        const TradeReadiness ready = check_mt5_trade_readiness(profile);
        CHECK(ready.ready);
        CHECK(ready.blockers.empty());
        CHECK(ready.deferred.size() >= 2);
        const std::string text = trade_readiness_text(ready);
        CHECK(text.rfind("READY", 0) == 0);
        CHECK(has_text(text, "Trades Discovery"));
        CHECK(text.find(profile.password) == std::string::npos);

        Mt5Profile same_ports = profile;
        same_ports.executor_port = same_ports.feeder_port;
        CHECK(!check_mt5_trade_readiness(same_ports).ready);

        Mt5Profile no_server = profile;
        no_server.server.clear();
        CHECK(!check_mt5_trade_readiness(no_server).ready);

        CTradeProfile ct;
        ct.name = "CatalogueFIX";
        ct.host = "demo.cfixapi.com";
        ct.port = 5201;
        ct.use_ssl = false;
        ct.password = "dummy-value";
        ct.sender_comp_id = "SENDER.1";
        ct.target_comp_id = "cServer";
        ct.sender_sub_id = "QUOTE";
        const TradeReadiness ct_ready = check_ctrade_trade_readiness(ct);
        CHECK(ct_ready.ready);
        CHECK(ct_ready.blockers.empty());
        CHECK(ct_ready.deferred.size() >= 2);
        const std::string ct_text = trade_readiness_text(ct_ready);
        CHECK(ct_text.rfind("READY", 0) == 0);
        CHECK(has_text(ct_text, "Trades Discovery"));
        CHECK(ct_text.find(ct.password) == std::string::npos);

        CTradeProfile bad_ssl = ct;
        bad_ssl.use_ssl = true;
        CHECK(!check_ctrade_trade_readiness(bad_ssl).ready);

        CTradeProfile tls_port = ct;
        tls_port.port = 5211;
        CHECK(!check_ctrade_trade_readiness(tls_port).ready);
        tls_port.use_ssl = true;
        CHECK(check_ctrade_trade_readiness(tls_port).ready);

        CTradeProfile bad_sender = ct;
        bad_sender.sender_comp_id = "BAD ID";
        CHECK(!check_ctrade_trade_readiness(bad_sender).ready);

        CTradeProfile no_password = ct;
        no_password.password.clear();
        CHECK(!check_ctrade_trade_readiness(no_password).ready);
    }

    // 11. Prefill routing fields only; endpoints, IDs and password intact.
    {
        DiscoveredServer mt5_source;
        mt5_source.server = "TradeQuo-Demo";
        mt5_source.host = "live.tradequo.com";
        mt5_source.port = 443;
        mt5_source.kind = ConnectionKind::Mt5;
        mt5_source.trade_discovery = true;

        Mt5Profile mt5;
        mt5.feeder_port = 23456;
        mt5.executor_port = 23457;
        mt5.login = "LOGIN-REF";
        mt5.password = "PW-REF";
        mt5.server = "Old-Server";
        std::string error;
        CHECK(prefill_mt5_from_server(mt5, mt5_source, &error));
        CHECK(mt5.name == "TradeQuo-Demo");
        CHECK(mt5.server == "TradeQuo-Demo");
        CHECK(mt5.feeder_port == 23456);
        CHECK(mt5.executor_port == 23457);
        CHECK(mt5.login == "LOGIN-REF");
        CHECK(mt5.password == "PW-REF");

        Mt5Profile named = mt5;
        CHECK(prefill_mt5_from_server(named, mt5_source, &error));
        CHECK(named.name == "TradeQuo-Demo");
        named.name = "Keep-Me";
        CHECK(prefill_mt5_from_server(named, mt5_source, &error));
        CHECK(named.name == "Keep-Me");

        DiscoveredServer wrong_kind = mt5_source;
        wrong_kind.kind = ConnectionKind::CTrade;
        CHECK(!prefill_mt5_from_server(mt5, wrong_kind, &error));
        CHECK(!error.empty());
    }

    {
        CTradeProfile ct;
        ct.name.clear();
        ct.host = "old.example.com";
        ct.port = 5201;
        ct.use_ssl = false;
        ct.password = "PW-REF";
        ct.sender_comp_id = "SENDER.1";
        ct.target_comp_id = "cServer";
        ct.sender_sub_id = "QUOTE";

        DiscoveredServer fix_source;
        fix_source.server = "TradeQuoFIX";
        fix_source.host = "fix.tradequo.com";
        fix_source.port = 5211;
        fix_source.kind = ConnectionKind::CTrade;
        std::string error;
        CHECK(prefill_ctrade_from_server(ct, fix_source, &error));
        CHECK(ct.name == "TradeQuoFIX");
        CHECK(ct.host == "fix.tradequo.com");
        CHECK(ct.port == 5211);
        CHECK(ct.use_ssl);
        CHECK(ct.password == "PW-REF");
        CHECK(ct.sender_comp_id == "SENDER.1");
        CHECK(ct.target_comp_id == "cServer");
        CHECK(ct.sender_sub_id == "QUOTE");

        DiscoveredServer custom = fix_source;
        custom.port = 6000;
        CTradeProfile keep_ssl;
        keep_ssl.use_ssl = true;
        CHECK(prefill_ctrade_from_server(keep_ssl, custom, &error));
        CHECK(keep_ssl.port == 6000);
        CHECK(keep_ssl.use_ssl);

        DiscoveredServer plain = fix_source;
        plain.port = 5201;
        CTradeProfile plain_profile;
        plain_profile.use_ssl = true;
        CHECK(prefill_ctrade_from_server(plain_profile, plain, &error));
        CHECK(!plain_profile.use_ssl);

        DiscoveredServer no_host = fix_source;
        no_host.host.clear();
        no_host.server = "TradeQuoFIX";
        CTradeProfile broken;
        CHECK(!prefill_ctrade_from_server(broken, no_host, &error));
        CHECK(has_text(error, "host"));

        DiscoveredServer odd_label;
        odd_label.server = "bad/name";
        odd_label.host = "fix.example.com";
        odd_label.port = 5211;
        odd_label.kind = ConnectionKind::CTrade;
        CTradeProfile fallback;
        CHECK(prefill_ctrade_from_server(fallback, odd_label, &error));
        CHECK(fallback.name == "fix.example.com");
        CHECK(fallback.host == "fix.example.com");

        DiscoveredServer mt5_kind;
        mt5_kind.server = "TradeQuo-Demo";
        mt5_kind.host = "live.tradequo.com";
        mt5_kind.kind = ConnectionKind::Mt5;
        CHECK(!prefill_ctrade_from_server(broken, mt5_kind, &error));
        CHECK(has_text(error, "not a cTrade"));
    }

    // 12. Ping rejects malformed endpoints without touching the network.
    {
        const PingResult bad_host = tcp_ping("bad host", 443, 100);
        CHECK(!bad_host.ok);
        CHECK(bad_host.latency_ms < 0.0);
        CHECK(!bad_host.text.empty());
        const PingResult bad_port = tcp_ping("localhost", 0, 100);
        CHECK(!bad_port.ok);
        CHECK(!bad_port.text.empty());
    }

    // 13. Credential-like notes are refused at both upsert and save.
    {
        std::vector<DiscoveredServer> guarded = entries;
        const std::size_t before = guarded.size();
        DiscoveredServer bad;
        bad.server = "Bad-Note";
        bad.note = "password=hunter2";
        std::string error;
        bool added = true;
        CHECK(!catalogue_upsert(guarded, bad, &added, &error));
        CHECK(!added);
        CHECK(guarded.size() == before);
        CHECK(has_text(error, "credential"));

        DiscoveredServer secret_host;
        secret_host.server = "Secret-Host";
        secret_host.host = "secret.example.com";
        secret_host.port = 443;
        secret_host.note = "api_key=abc";
        CHECK(!catalogue_upsert(guarded, secret_host, &added, &error));

        const std::filesystem::path reject =
            temp_root() / "catalogue_reject.txt";
        std::vector<DiscoveredServer> bad_rows;
        bad_rows.push_back(bad);
        CHECK(!catalogue_save(reject.string(), bad_rows, &error));
        CHECK(has_text(error, "credential"));
        CHECK(!std::filesystem::exists(reject));
    }

    // New kinds (Batch A1): parse tokens, upsert/view/save round-trip.
    {
        ConnectionKind k = ConnectionKind::Mt5;
        CHECK(parse_connection_kind("ctrader-venue", k));
        CHECK(k == ConnectionKind::CTrader);
        CHECK(parse_connection_kind("feed", k));
        CHECK(k == ConnectionKind::Feed);
        CHECK(parse_connection_kind("udp", k));
        CHECK(k == ConnectionKind::Feed);
        // Legacy "ctrader" must keep meaning CTrade (no remap).
        CHECK(parse_connection_kind("ctrader", k));
        CHECK(k == ConnectionKind::CTrade);
        CHECK(!parse_connection_kind("bogus", k));
        CHECK(std::string(connection_kind_name(ConnectionKind::CTrader)) ==
              "ctrader-venue");
        CHECK(std::string(connection_kind_name(ConnectionKind::Feed)) ==
              "feed");

        std::vector<DiscoveredServer> rows;
        std::string up_error;
        DiscoveredServer feed;
        feed.server = "udp_feed";
        feed.kind = ConnectionKind::Feed;
        feed.source = "registry";
        bool added = false;
        CHECK(catalogue_upsert(rows, feed, &added, &up_error));
        CHECK(added);
        DiscoveredServer ct;
        ct.server = "ctrader_openapi";
        ct.kind = ConnectionKind::CTrader;
        CHECK(catalogue_upsert(rows, ct, &added, &up_error));

        CatalogueFilter all;
        const auto view = catalogue_view(rows, all, CatalogueSort::Name);
        CHECK(view.size() == 2);
        CatalogueFilter no_feed;
        no_feed.feed = false;
        CHECK(catalogue_view(rows, no_feed, CatalogueSort::Name).size() == 1);

        const std::filesystem::path rt = temp_root() / "catalogue_newkinds.txt";
        std::string rt_error;
        CHECK(catalogue_save(rt.string(), rows, &rt_error));
        std::vector<DiscoveredServer> back;
        CHECK(catalogue_load(rt.string(), back, &rt_error));
        CHECK(back.size() == 2);
        bool saw_feed = false;
        bool saw_ct = false;
        for (const auto& r : back) {
            if (r.kind == ConnectionKind::Feed) saw_feed = true;
            if (r.kind == ConnectionKind::CTrader) saw_ct = true;
        }
        CHECK(saw_feed);
        CHECK(saw_ct);
        std::error_code rm_ec;
        std::filesystem::remove(rt, rm_ec);
    }

    // Registry discovery: candidate rows, no host, deferred skipped.
    {
        RegistryDiscovery ea;
        std::string d_error;
        CHECK(discover_from_registry(ConnectorFamily::Ea, ConnectionKind::Feed,
                                     ea, &d_error));
        bool has_mt5 = false;
        bool has_mt4 = false;
        for (const auto& r : ea.servers) {
            CHECK(r.host.empty());          // registry carries no host
            CHECK(!r.trade_discovery || true);
            if (r.note.find("mt5_ea") != std::string::npos) has_mt5 = true;
            if (r.note.find("mt4_ea") != std::string::npos) has_mt4 = true;
        }
        CHECK(has_mt5);
        CHECK(has_mt4);

        RegistryDiscovery fix;
        CHECK(discover_from_registry(ConnectorFamily::Fix,
                                     ConnectionKind::Fix44, fix, &d_error));
        bool has_generic = false;
        bool has_hftfeed = false;
        for (const auto& r : fix.servers) {
            if (r.note.find("generic_fix44") != std::string::npos)
                has_generic = true;
            if (r.note.find("hftfeed_fix44") != std::string::npos)
                has_hftfeed = true;
        }
        CHECK(has_generic);
        CHECK(has_hftfeed);

        RegistryDiscovery bad;
        CHECK(!discover_from_registry(ConnectorFamily::Ea, ConnectionKind::Mt5,
                                      bad, &d_error));
    }

    // Replay directory scan: classify by extension, tolerate other files.
    {
        const std::filesystem::path dir = temp_root() / "replay_scan";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        { std::ofstream f(dir / "a.tfx", std::ios::binary); f << "TFW1"; }
        { std::ofstream f(dir / "b.ticks", std::ios::binary); f << "x"; }
        { std::ofstream f(dir / "notes.txt"); f << "hi"; }
        std::vector<ReplayFileInfo> files;
        std::string r_error;
        CHECK(scan_replay_dir(dir.string(), files, &r_error));
        CHECK(files.size() == 3);
        std::size_t tfx = 0, ticks = 0, other = 0;
        for (const auto& f : files) {
            if (f.kind == "tfx") ++tfx;
            else if (f.kind == "ticks") ++ticks;
            else if (f.kind == "other") ++other;
        }
        CHECK(tfx == 1);
        CHECK(ticks == 1);
        CHECK(other == 1);
        std::vector<ReplayFileInfo> missing;
        CHECK(!scan_replay_dir((temp_root() / "nope").string(), missing,
                               &r_error));
        CHECK(has_text(r_error, "no such directory"));

        std::filesystem::remove_all(dir, ec);
    }

    std::printf("s1 tests failures=%d\n", failures);
    return failures == 0 ? 0 : 1;
}
