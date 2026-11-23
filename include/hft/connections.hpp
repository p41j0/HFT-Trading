#pragma once
// Connection profiles for the desktop UI "Connections" window and the
// engine's startup overrides. Persisted OUTSIDE the repo at
// %LOCALAPPDATA%\hft-platform\connections.json; password fields are
// DPAPI-encrypted (machine+user bound, prefix "DPAPI|") — the repo policy
// "secrets never in config files" is preserved.
//
// MT5 bridge note: MqlPriceFeeder/MqlTradeExecutor connect over TCP ports —
// MT5 login/password/server belong to the TERMINAL login (kept as reference
// fields here, marked informational in the UI).

#include <cstdint>
#include <string>

namespace hft {

struct Mt5Connection {
    std::string name = "TradeQuo";        // tab label
    std::string login;                    // terminal login (reference)
    std::string password;                 // terminal login (DPAPI, reference)
    std::string server;                   // TradeQuo-Demo (reference)
    std::uint16_t feeder_port = 20003;    // MqlPriceFeeder TCP port
    std::uint16_t executor_port = 21003;  // MqlTradeExecutor TCP port
};

struct CfixConnection {
    std::string name = "ICMarkets cFIX";
    std::string host = "demo.cfixapi.com";
    int port_plain = 5201;
    int port_ssl = 5211;
    bool use_ssl = false;                 // TlsSocket wrap (5211) — plain 5201 proven
    std::string password;                 // FIX API password (DPAPI)
    std::string sender_comp_id = "demo.icmarkets.10139618";
    std::string target_comp_id = "cServer";
    std::string sender_sub_id = "QUOTE";
};

struct HftfeedConnection {
    std::string name = "hftfeed";
    std::string login;                    // portal e-mail (553= FIX Username)
    std::string password;                 // portal password (DPAPI)
    std::string host = "fix-server.hftfeed.com";
    int port = 9030;
    std::string sender_comp_id;           // shown on the hftfeed Connection page
    std::string target_comp_id = "FixServer";
    std::string sender_sub_id = "QUOTE";
    std::string target_sub_id = "QUOTE";
};

struct Connections {
    Mt5Connection mt5;
    CfixConnection cfix;
    HftfeedConnection hftfeed;
};

// Load/save %LOCALAPPDATA%\hft-platform\connections.json (flat JSON, passwords
// DPAPI-wrapped). load() decrypts in place; missing file returns defaults.
Connections load_connections();

// True when the Connections-window store actually exists. The engine must
// only let the store override repo config when it was really saved (its
// built-in defaults must not silently replace config values).
bool connections_store_exists();
bool save_connections(const Connections& c);

// DPAPI helpers (exposed for tests)
std::string dpapi_protect(const std::string& plain);
std::string dpapi_unprotect(const std::string& stored); // "" on failure

} // namespace hft
