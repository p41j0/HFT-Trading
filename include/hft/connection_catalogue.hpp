#pragma once
// S1 Connections catalogue.
//
// A credential-free inventory of MT5 / cTrade / FIX 4.4 endpoints discovered
// from an MT5 terminal server export or an INI file, or entered by hand. An
// entry holds routing metadata only: display name, host, port, kind and
// a trade-discovery hint found in the source file. Account logins and
// passwords never belong here and are never selected as an entry; ProfileStore
// remains the only place that keeps DPAPI-wrapped secrets.
//
// Offline rules:
//   - scanning reads a bounded file (8 MiB) and keeps only host-shaped ASCII
//     or UTF-16LE tokens and recognizable server labels; other free-form
//     bytes are ignored and never stored;
//   - leaves whose names look like an account/password store are refused;
//     an encoded/opaque terminal file simply yields 0 rows;
//   - latency is measured only by an explicit tcp_ping() call and is kept in
//     memory, never persisted;
//   - the catalogue file (flat, line oriented, 256 KiB cap) lives next to the
//     profiles under %LOCALAPPDATA%\hft-platform, outside the repo.

#include "connection_profiles.hpp"
#include "connections.hpp"
#include "connector_catalogue.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace hft {

enum class ConnectionKind : std::int32_t {
    Mt5     = 0,
    CTrade  = 1,
    Fix44   = 2,
    Mt4     = 3,   // MT4 terminal server list (servers.ini / *.srv)
    CTrader = 4,   // cTrader venue (FIX or Open API) discovered from registry
    Feed    = 5,   // local market-data source: UDP / DPDK / Replay
};

const char* connection_kind_name(ConnectionKind kind) noexcept;
bool parse_connection_kind(std::string_view text, ConnectionKind& out) noexcept;

struct DiscoveredServer {
    std::string    server;      // display / MT5 server reference
    std::string    host;        // network host when the source had one
    std::uint16_t  port = 0;    // 0 = unknown
    ConnectionKind kind = ConnectionKind::Mt5;
    bool           trade_discovery = false; // explicit flag in the source
    std::string    source;      // leaf file name only, never a full path
    std::string    note;        // bounded ASCII, no file values
    double         latency_ms = -1.0; // session-only probe result
};

struct ServerScan {
    std::vector<DiscoveredServer> servers;
    std::size_t bytes_read = 0;
    bool        binary = false;    // binary/UTF-16 extraction was used
    bool        truncated = false; // entry cap hit
    // Kind stamped on every produced row. Set by the caller (MT5 export vs MT4
    // servers.ini) so one parser can serve both terminals.
    ConnectionKind kind = ConnectionKind::Mt5;
};

// Upper bounds are part of the fail-closed contract.
constexpr std::size_t kServerScanMaxBytes = 8u * 1024u * 1024u;
constexpr std::size_t kCatalogueMaxEntries = 512;
constexpr std::size_t kCatalogueMaxFileBytes = 256u * 1024u;

// Scan a terminal server export. The leaf name is refused when it looks like
// an account, login, credential, password, secret or token store, so an
// accidental accounts.dat pick never reaches the parser.
//
// `kind` tags every produced row: ConnectionKind::Mt5 for an MT5 export,
// ConnectionKind::Mt4 for an MT4 servers.ini / *.srv. The old name
// scan_mt5_server_file is kept as a thin wrapper (kind = Mt5) so existing
// callers and tests stay valid.
bool scan_server_file(const std::string& path, ConnectionKind kind,
                      ServerScan& out, std::string* error = nullptr);
bool scan_mt5_server_file(const std::string& path, ServerScan& out,
                          std::string* error = nullptr);

// Same parser over already-loaded text (tests / clipboard import).
bool scan_server_text(std::string_view text, std::string_view source_leaf,
                      ConnectionKind kind, ServerScan& out,
                      std::string* error = nullptr);
bool scan_mt5_server_text(std::string_view text,
                          std::string_view source_leaf,
                          ServerScan& out, std::string* error = nullptr);

// Stable identity: host:port when a host is known, otherwise the label.
std::string catalogue_key(std::string_view server, std::string_view host,
                          std::uint16_t port);

// Insert or update one entry. `added` is true for a new key. The measured
// latency of an existing row is preserved unless the incoming entry has one.
bool catalogue_upsert(std::vector<DiscoveredServer>& entries,
                      DiscoveredServer server, bool* added = nullptr,
                      std::string* error = nullptr);
bool catalogue_remove(std::vector<DiscoveredServer>& entries,
                      std::string_view key) noexcept;
const DiscoveredServer* catalogue_find(
    const std::vector<DiscoveredServer>& entries, std::string_view key) noexcept;

struct CatalogueFilter {
    std::string text;       // case-insensitive across server/host/source/note
    bool        mt5 = true;
    bool        ctrade = true;
    bool        fix44 = true;
    bool        mt4 = true;
    bool        ctrader = true;  // ConnectionKind::CTrader
    bool        feed = true;     // ConnectionKind::Feed
    bool        trade_only = false;
    bool        reachable_only = false; // latency_ms >= 0
};

enum class CatalogueSort {
    Name    = 0,
    Latency = 1,
};

std::vector<const DiscoveredServer*> catalogue_view(
    const std::vector<DiscoveredServer>& entries,
    const CatalogueFilter& filter, CatalogueSort sort);


// Load/save the credential-free catalogue. Load keeps at most the cap and
// refuses malformed, oversized or unknown-kind lines. Save is atomic via
// <path>.tmp + readback, and never writes a latency value.
bool catalogue_load(const std::string& path,
                    std::vector<DiscoveredServer>& entries,
                    std::string* error = nullptr);
bool catalogue_save(const std::string& path,
                    const std::vector<DiscoveredServer>& entries,
                    std::string* error = nullptr);

// Host characters only (letters/digits/dot/hyphen); no scheme, path or port.
bool valid_network_host(std::string_view host) noexcept;

// --- Discovery (Batch A1) ---------------------------------------------------
// These functions only fill DiscoveredServer rows; they never write config,
// open a socket, or carry credentials.

// Candidat dari registry Connectors (bukan scan file). Hanya baris yang
// familinya cocok dengan `family` yang dikembalikan; baris Deferred dilewati.
struct RegistryDiscovery {
    std::vector<DiscoveredServer> servers;
    std::size_t skipped = 0; // registry rows filtered out (deferred/other family)
    std::string note;        // bounded ASCII summary
};
bool discover_from_registry(ConnectorFamily family,
                            ConnectionKind kind,
                            RegistryDiscovery& out,
                            std::string* error = nullptr);

// Isi direktori replay (.tfx / .ticks), satu level, tanpa membaca isi file.
struct ReplayFileInfo {
    std::string   leaf;   // nama file saja, bukan path
    std::uint64_t bytes = 0;
    std::string   kind;   // "tfx" | "ticks" | "other"
};
bool scan_replay_dir(const std::string& dir,
                     std::vector<ReplayFileInfo>& out,
                     std::string* error = nullptr);

struct PingResult {
    bool        ok = false;
    double      latency_ms = -1.0;
    int         error_code = 0;
    std::string text; // bounded ASCII; never includes a credential
};

// One explicit TCP connect (no payload, no protocol handshake) with a bounded
// timeout. Non-Windows builds report unsupported instead of pretending.
PingResult tcp_ping(std::string_view host, std::uint16_t port,
                    int timeout_ms = 800);

struct TradeReadiness {
    bool ready = false;
    std::vector<std::string> blockers; // required and missing
    std::vector<std::string> deferred; // live terminal/broker, not claimed
};

TradeReadiness check_mt5_trade_readiness(const Mt5Profile& profile);
TradeReadiness check_mt4_trade_readiness(const Mt4Profile& profile);
TradeReadiness check_ctrade_trade_readiness(const CTradeProfile& profile);

// One bounded ASCII line for the UI/audit trail. Never contains passwords.
std::string trade_readiness_text(const TradeReadiness& readiness);

// Prefill only routing fields. Existing endpoint ports, IDs and any password
// stay untouched; a new profile keeps ProfileStore defaults.
bool prefill_mt5_from_server(Mt5Profile& out, const DiscoveredServer& server,
                             std::string* error = nullptr);
bool prefill_mt4_from_server(Mt4Profile& out, const DiscoveredServer& server,
                             std::string* error = nullptr);
bool prefill_ctrade_from_server(CTradeProfile& out,
                                const DiscoveredServer& server,
                                std::string* error = nullptr);

} // namespace hft
