#pragma once
// S25 Connector SDK (phase 1): venue-neutral connector descriptors and offline
// session templates.
//
// This layer never opens a socket, never starts a session and never reads or
// stores a credential. It records which connector families the platform knows
// about, validates a routing spec (host, port, comp IDs, environment-variable
// names, symbol mapping), and renders a bounded ASCII template that an adapter
// can consume later.
//
// Maturity is explicit so the UI cannot imply live breadth:
//   - Native     implemented by this repository today (see provider_connector);
//   - Template   an offline session template exists, but the venue has not been
//                certified by this engine and no live adapter is claimed;
//   - Catalogued the WP7 documentation page is listed, but the mirror has no
//                settings body or this phase ships no template for it;
//   - Deferred   intentionally out of scope (remote relay).
// A Template/valid route means "the text can be rendered", never "the venue is
// connected".
//
// Secrets never enter ConnectorRoute. Only environment-variable NAMES are
// accepted, in dedicated *_env fields; password/API key values remain outside
// the repository and outside the template text.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace hft {

enum class ConnectorProtocol : std::uint8_t {
    CFix = 0,
    CTraderFix,
    CTraderApi,
    Fix,
    Fix44,
    Fix42,
    RestApi,
    WebSocketApi,
    RestAndWebSocket,
    Api,
    Itch,
    Mt5Ea,
    Mt4Ea,
    M4Server,
    M5Server,
    Udp,
    Dpdk,
    Replay,
    RemoteRelay,
    Universal,
    UniversalFast,
    Unknown,
};

enum class ConnectorFamily : std::uint8_t {
    Fix = 0,
    CTrader,
    Api,
    Itch,
    Ea,
    Server,
    NativeFeed,
    Replay,
    Remote,
    Universal,
    Unknown,
};

enum class ConnectorDirection : std::uint8_t {
    Quotes = 0,
    Orders,
    Both,
    Unknown,
};

enum class ConnectorMaturity : std::uint8_t {
    Native = 0,
    Template,
    Catalogued,
    Deferred,
};

// Which offline template (if any) belongs to the descriptor. None means this
// phase ships no template; native feeds keep their existing engine keys.
enum class ConnectorSessionKind : std::uint8_t {
    None = 0,
    Fix44,
    CryptoApi,
    Itch,
    MetaTraderEa,
    CtOpenApi,
};

const char* connector_protocol_name(ConnectorProtocol protocol) noexcept;
const char* connector_family_name(ConnectorFamily family) noexcept;
const char* connector_direction_name(ConnectorDirection direction) noexcept;
const char* connector_maturity_name(ConnectorMaturity maturity) noexcept;
const char* connector_session_kind_name(ConnectorSessionKind kind) noexcept;

bool parse_connector_protocol(std::string_view text,
                              ConnectorProtocol& out) noexcept;
bool parse_connector_family(std::string_view text,
                           ConnectorFamily& out) noexcept;
bool parse_connector_maturity(std::string_view text,
                              ConnectorMaturity& out) noexcept;

// One catalogue row. `provider_connector` is the value this engine already
// accepts in provider.<venue_id>.connector for a native adapter; it is empty
// for template/catalogue rows. `source_doc` is a WP7 documentation leaf name
// only (never a path or URL). `notes` is bounded ASCII.
struct ConnectorDescriptor {
    std::string          id;
    std::string          display;
    ConnectorProtocol    protocol = ConnectorProtocol::Unknown;
    ConnectorFamily      family = ConnectorFamily::Unknown;
    ConnectorDirection   direction = ConnectorDirection::Unknown;
    ConnectorMaturity    maturity = ConnectorMaturity::Catalogued;
    ConnectorSessionKind session = ConnectorSessionKind::None;
    std::uint16_t        default_port = 0; // 0 = venue assigns / unknown
    bool                 tls_default = false;
    std::string          provider_connector;
    std::string          source_doc;
    std::string          notes;
};

// Built-in catalogue (stable storage order; connector_view sorts explicitly).
// It includes every WP7 connector page plus the native adapters implemented in
// this repository.
const std::vector<ConnectorDescriptor>& connector_catalogue() noexcept;

const ConnectorDescriptor* find_connector(std::string_view id) noexcept;

std::string connector_default_password_env(std::string_view id);
std::string connector_default_api_key_env(std::string_view id);
std::string connector_default_api_secret_env(std::string_view id);
std::string connector_default_token_env(std::string_view id);

// Environment-variable NAME shape only: uppercase letters, digits and
// underscore, starting with a letter or underscore, 1..64 chars. A pasted
// secret value (lowercase, punctuation span, space) is rejected.
bool connector_env_name_valid(std::string_view name) noexcept;

// Loopback-only EA bridges: an IPv4 127.0.0.0/8 literal. The MQL4/MQL5
// EA host field used by this repository is an IPv4 literal, so a hostname or
// IPv6 spelling would validate here but fail in the terminal.
bool connector_loopback_host(std::string_view host) noexcept;

struct ConnectorFilter {
    std::string text; // case-insensitive id/display/protocol/source/notes
    bool fix = true;
    bool ct_trader = true;
    bool api = true;
    bool itch = true;
    bool ea = true;
    bool server = true;
    bool native_feed = true;
    bool replay = true;
    bool remote = true;
    bool universal = true;
    bool native = true;
    bool template_ready = true;
    bool catalogued = true;
    bool deferred = false;
};

enum class ConnectorSort {
    Name = 0,
    Maturity,
    Protocol,
};

std::vector<const ConnectorDescriptor*> connector_view(
    const ConnectorFilter& filter, ConnectorSort sort);

// Deterministic symbol map: "FROM=TO,FROM2=TO2". FROM matching is ASCII
// case-insensitive; duplicate FROM keys are refused. Max 64 pairs, 64 chars
// per side.
bool parse_connector_symbol_map(
    std::string_view text,
    std::vector<std::pair<std::string, std::string>>& out,
    std::string* error = nullptr);

// Exact map first, then symbol+suffix when the map has no entry, else symbol.
bool map_connector_symbol(std::string_view symbol_map,
                          std::string_view symbol_suffix,
                          std::string_view symbol, std::string& wire,
                          std::string* error = nullptr);

struct ConnectorRoute {
    std::string   host;
    std::uint16_t port = 0;

    // MT4/MT5 EA bridge: separate feeder and executor listeners.
    std::uint16_t executor_port = 0;

    bool          tls = false;
    std::string   tls_version = "TLS12";
    bool          udp = false; // ITCH transport: false = TCP

    std::string   sender_comp_id;
    std::string   target_comp_id;
    std::string   sender_sub_id;
    std::string   target_sub_id;
    std::string   username;
    std::string   account;

    int           heart_bt_int = 30;
    bool          reset_seq = true;

    // Environment-variable names only. Never values.
    std::string   password_env;
    std::string   api_key_env;
    std::string   api_secret_env;
    std::string   token_env;
    std::string   client_secret_env;
    std::string   access_token_env;

    std::string   symbol_map;
    std::string   symbol_suffix;

    std::string   rest_path = "/";
    std::string   ws_path = "/";
    std::string   multicast_group;
    std::string   interface_name;
    std::uint32_t magic_base = 1000000;

    // cFIX wire conventions carried into the FIX 4.4 template.
    bool          volume_in_units = false;
    bool          omit_time_in_force = false;
    bool          omit_handl_inst = false;
    bool          md_update_type_incremental = false;
};

struct ConnectorValidation {
    bool ready = false; // the offline template can be rendered
    std::vector<std::string> blockers; // required and invalid
    std::vector<std::string> deferred; // live work, never claimed here
};

ConnectorValidation validate_connector_route(const ConnectorDescriptor& desc,
                                             const ConnectorRoute& route);

// Renders a bounded ASCII (< 64 KiB) template. Returns false when the route is
// blocked or the descriptor ships no template; out is cleared on failure.
bool render_connector_template(const ConnectorDescriptor& desc,
                               const ConnectorRoute& route,
                               std::string& out,
                               std::string* error = nullptr);

// One bounded ASCII line for the UI: READY/BLOCKED plus blocker/deferred text.
std::string connector_validation_text(const ConnectorValidation& validation);

} // namespace hft
