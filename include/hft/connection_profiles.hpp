#pragma once
// Named connection profiles for the desktop launcher.
//
// Profiles live OUTSIDE the repository:
//   %LOCALAPPDATA%\hft-platform\profiles\mt5\<name>.json
//   %LOCALAPPDATA%\hft-platform\profiles\mt4\<name>.json
//   %LOCALAPPDATA%\hft-platform\profiles\ctrade\<name>.json
//
// Passwords are DPAPI-encrypted (current Windows user) before they touch
// disk. The engine accepts a profile by name on its command line:
//   --mt5-profile=<name>      --ctrade-profile=<name>
//   --mt5-profile-a=<name>    --mt5-profile-b=<name>
//   --mt4-profile-a=<name>    --mt4-profile-b=<name>
// so a password never appears in argv, a shortcut, or the repo config.

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace hft {

struct Mt5Profile {
    std::string   name;
    std::uint16_t feeder_port = 20003;   // MqlPriceFeeder listener
    std::uint16_t executor_port = 21003; // MqlTradeExecutor listener
    std::string   login;                 // terminal reference only
    std::string   password;              // terminal reference only (DPAPI)
    std::string   server;                // terminal reference only
};

struct Mt4Profile {
    std::string   name;
    std::uint16_t feeder_port = 20004;   // MqlPriceFeeder listener (MT4)
    std::uint16_t executor_port = 21004; // MqlTradeExecutor listener (MT4)
    std::string   login;                 // terminal reference only
    std::string   password;              // terminal reference only (DPAPI)
    std::string   server;                // terminal reference only
};

struct CTradeProfile {
    std::string   name;
    std::string   host = "demo.cfixapi.com";
    std::uint16_t port = 5201;            // quote session, plain TCP / 5211 TLS
    bool          use_ssl = false;       // wrap the FIX sessions with TlsSocket
    std::string   password;              // FIX API password (DPAPI)
    std::string   sender_comp_id;
    std::string   target_comp_id = "cServer";
    std::string   sender_sub_id = "QUOTE";
    // FIX tag 553 (Username = account id). Sent on Logon; must match the
    // account the SenderCompID belongs to. Empty -> engine falls back to the
    // config cfix_username.
    std::string   username;
};

// Two named MT5/MT4 profiles can point at the same broker account. The engine
// must not run both TwoLeg legs on one account even when the display names
// differ, so identity is login + server (server is case-insensitive). Empty
// fields cannot prove identity and return false.
inline bool same_broker_account(std::string_view login_a,
                                std::string_view server_a,
                                std::string_view login_b,
                                std::string_view server_b) {
    if (login_a.empty() || login_b.empty() || server_a.empty() ||
        server_b.empty())
        return false;
    if (login_a != login_b) return false;
    if (server_a.size() != server_b.size()) return false;
    for (std::size_t i = 0; i < server_a.size(); ++i) {
        const int ca = std::tolower(static_cast<unsigned char>(server_a[i]));
        const int cb = std::tolower(static_cast<unsigned char>(server_b[i]));
        if (ca != cb) return false;
    }
    return true;
}

// A profile name becomes a file name, so it must stay portable and free of
// path separators. Leading/trailing spaces, trailing dots, device names
// (CON, NUL, COM1, ...) and the Windows reserved characters are rejected.
bool profile_name_valid(std::string_view name,
                        std::string* error = nullptr);

std::string profile_default_root(); // "" when unavailable

class ProfileStore {
public:
    ProfileStore(); // default LOCALAPPDATA root
    explicit ProfileStore(std::string root);

    const std::string& root() const noexcept { return root_; }
    bool available() const noexcept; // Windows + non-empty root

    std::vector<Mt5Profile>   mt5_profiles(std::string* error = nullptr) const;
    std::vector<Mt4Profile>   mt4_profiles(std::string* error = nullptr) const;
    std::vector<CTradeProfile> ctrade_profiles(std::string* error = nullptr) const;

    bool load_mt5(std::string_view name, Mt5Profile& out,
                  std::string* error = nullptr) const;
    bool load_mt4(std::string_view name, Mt4Profile& out,
                  std::string* error = nullptr) const;
    bool load_ctrade(std::string_view name, CTradeProfile& out,
                     std::string* error = nullptr) const;

    bool save_mt5(const Mt5Profile& p, std::string* error = nullptr) const;
    bool save_mt4(const Mt4Profile& p, std::string* error = nullptr) const;
    bool save_ctrade(const CTradeProfile& p, std::string* error = nullptr) const;

    bool delete_mt5(std::string_view name, std::string* error = nullptr) const;
    bool delete_mt4(std::string_view name, std::string* error = nullptr) const;
    bool delete_ctrade(std::string_view name,
                       std::string* error = nullptr) const;

private:
    std::string root_;
};

// Suggested unique display names for the "+" action.
std::string next_mt5_name(const std::vector<Mt5Profile>& existing);
std::string next_mt4_name(const std::vector<Mt4Profile>& existing);
std::string next_ctrade_name(const std::vector<CTradeProfile>& existing);

} // namespace hft
