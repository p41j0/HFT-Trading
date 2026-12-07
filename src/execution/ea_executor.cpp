#include "hft/ea_executor.hpp"

#include "hft/execution_policy.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <utility>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")
#endif
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace hft {
namespace {

#ifdef _WIN32
// One shared WSA init for all sockets in the process (same as sources.cpp).
struct WsaInit {
    WsaInit() { WSAStartup(MAKEWORD(2, 2), &data); }
    ~WsaInit() { WSACleanup(); }
    WSADATA data;
};
WsaInit& wsa() {
    static WsaInit init;
    return init;
}
#endif

constexpr int kMaxReportsPerPoll = 64;
constexpr std::size_t kAccLimit  = 65536; // runaway stream — drop

void close_socket(std::intptr_t fd) {
#ifdef _WIN32
    if (fd >= 0) closesocket(static_cast<SOCKET>(fd));
#else
    if (fd >= 0) ::close(static_cast<int>(fd));
#endif
}

// Send a full buffer on a socket; false = peer gone (caller disconnects).
bool send_all(std::intptr_t fd, const std::string& data) {
    std::size_t sent = 0;
    while (sent < data.size()) {
#ifdef _WIN32
        const int n = ::send(static_cast<SOCKET>(fd), data.data() + sent,
                             static_cast<int>(data.size() - sent), 0);
#else
        const auto n = ::send(static_cast<int>(fd), data.data() + sent,
                              data.size() - sent, MSG_NOSIGNAL);
#endif
        if (n <= 0) return false;
        sent += static_cast<std::size_t>(n);
    }
    return true;
}

} // namespace

// --- wire helpers -----------------------------------------------------------

// ORDER|<id>|<BUY|SELL>|<SYMBOL>|<lots>|<close_position_ticket>
//                      |<type>|<price> (optional for LIMIT/STOP/POSTONLY)
std::string build_ea_command(const OrderRequest& req, std::uint64_t id) {
    std::string cmd;
    cmd.reserve(80);
    cmd += "ORDER|";
    cmd += std::to_string(id);
    cmd += '|';
    cmd += req.side == Side::Buy ? "BUY" : "SELL";
    cmd += '|';
    cmd += req.symbol;
    cmd += '|';
    cmd += lots_to_string(req.qty);
    cmd += '|';
    cmd += std::to_string(req.position_id);
    // S11: optional execution policy. Appending it only when configured keeps
    // the legacy 6/8-field wire valid for an older EA binary.
    const bool policy =
        req.policy_set &&
        (req.magic != 0 || req.comment[0] != '\0' ||
         req.fill_policy != FillPolicy::Auto ||
         req.deviation_points != 0 ||
         (req.type != OrderType::Market && req.pending_ttl_ms != 0));
    if (policy) {
        cmd += "|POLICY|";
        cmd += std::to_string(req.magic);
        cmd += '|';
        cmd += req.comment[0] != '\0' ? req.comment : "-";
        cmd += '|';
        cmd += fill_policy_name(req.fill_policy);
        cmd += '|';
        cmd += std::to_string(req.deviation_points);
        cmd += '|';
        cmd += std::to_string(req.pending_ttl_ms);
    }
    if (req.type != OrderType::Market) {
        const char* ty = "LIMIT";
        if (req.type == OrderType::Stop) ty = "STOP";
        else if (req.type == OrderType::PostOnly) ty = "POSTONLY";
        cmd += '|';
        cmd += ty;
        cmd += '|';
        cmd += px_to_string(req.limit_price);
    }
    // R-04: using AUTH token-only (HMAC rejected - local EA can read secrets)
    cmd += '\n';
    return cmd;
}

// S8: broker-side protective bracket. Absolute prices; 0 leaves that side
// untouched (the EA keeps an existing level when 0 is sent).
std::string build_ea_protect(std::uint64_t ticket, Px sl_px, Px tp_px) {
    if (ticket == 0) return {};
    std::string cmd;
    cmd.reserve(64);
    cmd += "PROTECT|";
    cmd += std::to_string(ticket);
    cmd += '|';
    cmd += sl_px > 0 ? px_to_string(sl_px) : "0";
    cmd += '|';
    cmd += tp_px > 0 ? px_to_string(tp_px) : "0";
    cmd += '\n';
    return cmd;
}

// REPORT|<id>|<FILLED|PARTIAL_FILL|REJECTED>|<lots>|<price>|<position_ticket>
//        [|<position_lots>]
// The trailing position_lots is the broker's remaining volume after this deal
// (MT5 PositionGetDouble(POSITION_VOLUME)). Older EAs omit it; then
// position_qty stays -1 and the engine falls back to incremental accounting.
bool parse_ea_report(const std::string& line, ExecutionReport& out) {
    out = ExecutionReport{};
    if (line.rfind("REPORT|", 0) != 0) return false;

    std::size_t pos = 7;
    const auto next_field = [&line](std::size_t& p) {
        const std::size_t nl = line.find('|', p);
        std::string f;
        if (nl == std::string::npos) {
            f = line.substr(p);
            p = std::string::npos;
        } else {
            f = line.substr(p, nl - p);
            p = nl + 1;
        }
        return f;
    };

    const std::string id_f = next_field(pos);
    const std::string st_f = next_field(pos);
    const std::string qty_f = next_field(pos);
    const std::string px_f  = next_field(pos);
    const std::string pos_f = next_field(pos);
    std::string pos_qty_f;
    if (pos != std::string::npos) pos_qty_f = next_field(pos);
    // L1 blank-spot deltas (optional trailing fields; absent on older EA).
    std::string acc_dt_f;
    std::string deal_dt_f;
    std::string acc_px_f;
    if (pos != std::string::npos) acc_dt_f = next_field(pos);
    if (pos != std::string::npos) deal_dt_f = next_field(pos);
    if (pos != std::string::npos) acc_px_f = next_field(pos);
    if (id_f.empty() ||
        std::any_of(id_f.begin(), id_f.end(),
                    [](unsigned char c) { return c < '0' || c > '9'; }))
        return false; // ids are engine-allocated positive integers

    ExecutionReport rep{};
    rep.client_order_id = std::strtoull(id_f.c_str(), nullptr, 10);
    if (st_f == "FILLED")            std::strcpy(rep.status, "FILLED");
    else if (st_f == "PARTIAL_FILL") std::strcpy(rep.status, "PARTIAL_FILL");
    else if (st_f == "REJECTED")     std::strcpy(rep.status, "REJECTED");
    else if (st_f == "NEW")          std::strcpy(rep.status, "NEW");
    else if (st_f == "CANCELLED")    std::strcpy(rep.status, "REJECTED");
    else return false;
    if (!parse_lots(qty_f, rep.filled_qty)) return false;
    rep.avg_price   = parse_px(px_f);
    rep.done_ns     = now_ns();
    rep.cumulative  = false; // EA reports the volume OF THIS deal
    rep.position_id = std::strtoull(pos_f.c_str(), nullptr, 10);
    if (!pos_qty_f.empty() &&
        !parse_lots(pos_qty_f, rep.position_qty))
        return false;
    // L1: parse the EA-relative deltas when present (non-empty). 0 = not
    // reported (sync MT4 / older EA); leave -1 when absent entirely.
    const auto parse_ms = [](const std::string& s) -> std::int32_t {
        if (s.empty()) return -1;
        char* end = nullptr;
        const long v = std::strtol(s.c_str(), &end, 10);
        if (end == s.c_str()) return -1;
        return static_cast<std::int32_t>(v);
    };
    if (!acc_dt_f.empty())  rep.ea_acc_dt_ms  = parse_ms(acc_dt_f);
    if (!deal_dt_f.empty()) rep.ea_deal_dt_ms = parse_ms(deal_dt_f);
    if (!acc_px_f.empty())  rep.ea_acc_px     = parse_px(acc_px_f);

    out = rep;
    return true;
}

namespace {

std::vector<std::string> split_bar(const std::string& line) {
    std::vector<std::string> f;
    std::size_t start = 0;
    while (true) {
        const std::size_t bar = line.find('|', start);
        if (bar == std::string::npos) {
            f.push_back(line.substr(start));
            break;
        }
        f.push_back(line.substr(start, bar - start));
        start = bar + 1;
    }
    return f;
}

bool all_digits(const std::string& s) {
    return !s.empty() &&
           std::all_of(s.begin(), s.end(),
                       [](unsigned char c) { return c >= '0' && c <= '9'; });
}

} // namespace

// POS|<ticket>|<0=buy|1=sell>|<lots>|<price>|<symbol>
bool parse_ea_position(const std::string& line, TerminalTicket& out,
                       std::string& symbol) {
    if (line.rfind("POS|", 0) != 0) return false;
    const auto f = split_bar(line);
    if (f.size() < 6) return false;
    if (!all_digits(f[1]) || !all_digits(f[2])) return false;
    TerminalTicket t{};
    t.ticket = std::strtoull(f[1].c_str(), nullptr, 10);
    t.type   = std::atoi(f[2].c_str());
    if (t.ticket == 0 || (t.type != 0 && t.type != 1)) return false;
    if (!parse_lots(f[3], t.lots)) return false;
    t.price = parse_px(f[4]);
    symbol  = f[5];
    out     = t;
    return true;
}

// AUDITEND|<symbol>|<count>|<net>
// Count-only EA builds (pre ticket-list protocol) answer the AUDIT request with
// a single AUDIT|<symbol>|<count>|<net> line instead of POS|... + AUDITEND|...
// Same fields, so it is accepted as a terminator — but only when count==0:
// the flat case needs no ticket ids, while a non-flat count-only line cannot be
// matched to terminal tickets and must not masquerade as a complete snapshot.
bool parse_ea_audit_end(const std::string& line, TerminalSnapshot& out) {
    const bool audit_end  = line.rfind("AUDITEND|", 0) == 0;
    const bool count_only = !audit_end && line.rfind("AUDIT|", 0) == 0;
    if (!audit_end && !count_only) return false;
    const auto f = split_bar(line);
    if (f.size() < 4 || f[1].empty() || !all_digits(f[2])) return false;
    if (count_only && f[2] != "0") return false;
    out.symbol   = f[1];
    out.complete = true;
    out.ts_ns    = now_ns();
    return true;
}

bool ea_auth_matches(const std::string& expected, const std::string& line) {
    if (expected.empty()) return true;
    const std::string pre = "AUTH|";
    if (line.rfind(pre, 0) != 0) return false;
    if (line.size() != pre.size() + expected.size()) return false;
    unsigned char diff = 0;
    for (std::size_t i = 0; i < expected.size(); ++i)
        diff |= static_cast<unsigned char>(line[pre.size() + i]) ^
                static_cast<unsigned char>(expected[i]);
    return diff == 0;
}

namespace {

bool decimal_text(const std::string& s, std::size_t max_len) {
    if (s.empty() || s.size() > max_len) return false;
    bool digit = false;
    bool dot   = false;
    for (const char c : s) {
        if (c >= '0' && c <= '9') {
            digit = true;
        } else if (c == '.' && !dot) {
            dot = true;
        } else {
            return false;
        }
    }
    return digit;
}

bool eq_ci(const std::string& a, const char* b) {
    std::size_t i = 0;
    for (; i < a.size() && b[i] != '\0'; ++i) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
        if (ca != cb) return false;
    }
    return i == a.size() && b[i] == '\0';
}

bool parse_fill_modes(const std::string& text, std::uint32_t& mask) {
    mask = 0;
    if (text.empty()) return false;
    if (text == "-" || eq_ci(text, "none")) return true;
    std::size_t start = 0;
    while (start <= text.size()) {
        const std::size_t comma = text.find(',', start);
        const std::string token =
            text.substr(start, comma == std::string::npos
                                   ? std::string::npos
                                   : comma - start);
        if (eq_ci(token, "fok")) {
            mask |= static_cast<std::uint32_t>(FillModeBit::Fok);
        } else if (eq_ci(token, "ioc")) {
            mask |= static_cast<std::uint32_t>(FillModeBit::Ioc);
        } else if (eq_ci(token, "return")) {
            mask |= static_cast<std::uint32_t>(FillModeBit::Return);
        } else if (eq_ci(token, "boc")) {
            mask |= static_cast<std::uint32_t>(FillModeBit::Boc);
        } else {
            return false;
        }
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return mask != 0;
}

} // namespace

// SPEC|<symbol>|<digits>|<point>|<min_lots>|<max_lots>|<lot_step>|<stops_points>
//      |<freeze_points>|<fok,ioc,return,boc|->
bool parse_ea_symbol_spec(const std::string& line, SymbolSpec& out) {
    out = SymbolSpec{};
    if (line.rfind("SPEC|", 0) != 0) return false;
    const auto f = split_bar(line);
    if (f.size() != 10) return false;
    if (f[1].empty() || f[1].size() >= sizeof(out.symbol)) return false;
    for (const char c : f[1]) {
        if (static_cast<unsigned char>(c) < 0x21 ||
            static_cast<unsigned char>(c) > 0x7e)
            return false;
    }
    if (!all_digits(f[2]) || f[2].size() > 2) return false;
    if (!decimal_text(f[3], 20)) return false;
    if (!decimal_text(f[4], 12) || !decimal_text(f[5], 12) ||
        !decimal_text(f[6], 12))
        return false;
    if (!all_digits(f[7]) || f[7].size() > 9 ||
        !all_digits(f[8]) || f[8].size() > 9)
        return false;

    const int digits = std::atoi(f[2].c_str());
    const Px  point  = parse_px(f[3]);
    Lots mn = 0, mx = 0, st = 0;
    if (!parse_lots(f[4], mn) || !parse_lots(f[5], mx) ||
        !parse_lots(f[6], st))
        return false;
    std::uint32_t modes = 0;
    if (!parse_fill_modes(f[9], modes)) return false;
    if (digits < 0 || digits > 12 || point <= 0 || mn <= 0 || mx < mn ||
        st <= 0 || st > mx)
        return false;

    std::strncpy(out.symbol, f[1].c_str(), sizeof(out.symbol) - 1);
    out.digits        = digits;
    out.point         = point;
    out.min_lots      = mn;
    out.max_lots      = mx;
    out.lot_step      = st;
    out.stops_points  = std::atoi(f[7].c_str());
    out.freeze_points = std::atoi(f[8].c_str());
    out.fill_modes    = modes;
    return true;
}

// PROTECTED|<ticket>|<sl_price>|<tp_price>
// PROTECTFAIL|<ticket>|<err>|<sl_price>|<tp_price>
// protect_position() only proves the frame was sent; this is the venue answer.
bool parse_ea_protect_result(const std::string& line, ProtectResult& out) {
    out = ProtectResult{};
    const bool ok_line   = line.rfind("PROTECTED|", 0) == 0;
    const bool fail_line = line.rfind("PROTECTFAIL|", 0) == 0;
    if (!ok_line && !fail_line) return false;
    const auto f = split_bar(line);
    const std::size_t want = ok_line ? 4u : 5u;
    if (f.size() != want) return false;
    if (!all_digits(f[1]) || f[1].size() > 20) return false;
    const std::uint64_t ticket = std::strtoull(f[1].c_str(), nullptr, 10);
    if (ticket == 0) return false;
    std::size_t sl_i = 2;
    int err = 0;
    if (fail_line) {
        if (!all_digits(f[2]) || f[2].size() > 9) return false;
        err = std::atoi(f[2].c_str());
        sl_i = 3;
    }
    if (!decimal_text(f[sl_i], 20) || !decimal_text(f[sl_i + 1], 20))
        return false;
    out.ticket  = ticket;
    out.ok      = ok_line;
    out.error   = err;
    out.sl_px   = parse_px(f[sl_i]);
    out.tp_px   = parse_px(f[sl_i + 1]);
    return true;
}

// SYMBOL|<name>
// SYMBOLEND|<count>
// The terminal is the only source of truth for broker symbol suffixes. Names
// are printed verbatim; the engine decides whether a name fits its wire field.
bool parse_ea_symbol_line(const std::string& line, std::string& out) {
    out.clear();
    if (line.rfind("SYMBOL|", 0) != 0) return false;
    // "SYMBOLEND|" also starts with "SYMBOL", guard the exact verb.
    if (line.rfind("SYMBOLEND|", 0) == 0) return false;
    const std::string name = line.substr(7);
    if (name.empty() || name.size() > kEaSymbolNameMax) return false;
    for (const char c : name) {
        const unsigned char u = static_cast<unsigned char>(c);
        // Printable ASCII, but never the field separator: a name containing
        // '|' would make every later field shift.
        if (u < 0x21 || u > 0x7e || c == '|') return false;
    }
    out = name;
    return true;
}

bool parse_ea_symbol_end(const std::string& line, std::size_t& count) {
    count = 0;
    if (line.rfind("SYMBOLEND|", 0) != 0) return false;
    const std::string n = line.substr(10);
    if (n.empty() || n.size() > 6) return false;
    if (!all_digits(n)) return false;
    count = static_cast<std::size_t>(std::strtoul(n.c_str(), nullptr, 10));
    return count <= kEaSymbolListMax;
}

// --- venue ------------------------------------------------------------------

EaOrderVenue::EaOrderVenue(std::uint16_t port, std::string symbol_note,
                           std::uint64_t id_base, std::string auth_token)
    : port_(port), symbol_note_(std::move(symbol_note)), next_id_(id_base),
      auth_token_(std::move(auth_token)) {
#ifdef _WIN32
    wsa();
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return;
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    listen_fd_ = static_cast<std::intptr_t>(s);
#else
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return;
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
    listen_fd_ = static_cast<std::intptr_t>(s);
#endif

    sockaddr_in addr{};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = inet_addr("127.0.0.1"); // loopback only — EA bridge
    addr.sin_port        = htons(port_);

#ifdef _WIN32
    int reuse = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR,
               reinterpret_cast<const char*>(&reuse), sizeof(reuse));
    if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR ||
        listen(s, 1) == SOCKET_ERROR) {
        std::printf("ea executor: bind/listen :%u FAILED (WSA err %d)\n",
                    static_cast<unsigned>(port_), WSAGetLastError());
        closesocket(s);
        listen_fd_ = -1;
    }
#else
    int reuse = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0 ||
        listen(s, 1) < 0) {
        std::printf("ea executor: bind/listen :%u FAILED (errno %d)\n",
                    static_cast<unsigned>(port_), errno);
        ::close(s);
        listen_fd_ = -1;
    }
#endif
}

EaOrderVenue::~EaOrderVenue() {
    close_socket(client_fd_);
    close_socket(listen_fd_);
}

void EaOrderVenue::send_line(const std::string& line) {
    if (client_fd_ < 0) return;
    if (!send_all(client_fd_, line)) {
        close_socket(client_fd_);
        client_fd_ = -1;
        acc_.clear();
    }
}

// Crash recovery: ask the EA for a full position-ticket snapshot. A request
// arriving while the EA is detached is remembered and flushed on attach.
// Brokers can quote the same instrument under a different wire symbol; the
// engine always speaks the canonical symbol and this adapter translates only
// for the AUDIT round-trip.
std::string EaOrderVenue::audit_wire_symbol(const std::string& canonical) const {
    const auto it = canonical_to_wire_.find(canonical);
    return it == canonical_to_wire_.end() ? canonical : it->second;
}

std::string EaOrderVenue::audit_canonical_symbol(const std::string& wire) const {
    const auto it = wire_to_canonical_.find(wire);
    return it == wire_to_canonical_.end() ? wire : it->second;
}

void EaOrderVenue::request_audit(const char* symbol) {
    if (symbol == nullptr || symbol[0] == '\0') return;
    const std::string sym = audit_wire_symbol(std::string(symbol));
    want_[sym] = true;
    snapshots_.erase(sym); // a stale snapshot must not satisfy a fresh probe
    if (client_fd_ >= 0) send_line("AUDIT|" + sym + "\n");
}

bool EaOrderVenue::take_audit(TerminalSnapshot& out) {
    if (snapshots_.empty()) return false;
    auto it = snapshots_.begin();
    out = std::move(it->second);
    snapshots_.erase(it);
    out.symbol = audit_canonical_symbol(out.symbol);
    if (venue_id_ != 0) out.venue_id = venue_id_;
    for (auto& t : out.tickets)
        if (venue_id_ != 0) t.venue_id = venue_id_;
    return true;
}

void EaOrderVenue::flush_spec_requests() {
    if (client_fd_ < 0) return;
    for (auto& [canonical, pending] : want_spec_) {
        if (!pending) continue;
        const std::string wire = audit_wire_symbol(canonical);
        send_line("SPEC|" + wire + "\n");
        if (client_fd_ < 0) return; // peer gone: accept_client re-arms next time
        pending = false;
    }
}

void EaOrderVenue::request_symbol_spec(const char* symbol) {
    if (symbol == nullptr || symbol[0] == '\0') return;
    const std::string canonical(symbol);
    want_spec_[canonical]   = true;
    broker_specs_.erase(canonical);
    flush_spec_requests();
}

bool EaOrderVenue::take_symbol_spec(SymbolSpec& out) {
    if (spec_events_.empty()) return false;
    out = std::move(spec_events_.front());
    spec_events_.pop_front();
    if (venue_id_ != 0) out.venue_id = venue_id_;
    return true;
}

bool EaOrderVenue::query_symbol_spec(const char* symbol,
                                     SymbolSpec& out) const {
    if (symbol == nullptr || symbol[0] == '\0') return false;
    const auto it = broker_specs_.find(std::string(symbol));
    if (it == broker_specs_.end() || !it->second.valid()) return false;
    out = it->second;
    return true;
}

bool EaOrderVenue::cancel_order(std::uint64_t id) {
    if (client_fd_ < 0) return false;
    send_line("CANCEL|" + std::to_string(id) + "\n");
    return true;
}

bool EaOrderVenue::protect_position(std::uint32_t venue_id,
                                   std::uint64_t ticket,
                                   Px sl_px, Px tp_px) {
    if (client_fd_ < 0) return false;
    if (venue_id_ != 0 && venue_id != venue_id_) return false;
    if (ticket == 0 || (sl_px <= 0 && tp_px <= 0)) return false;
    const std::string cmd = build_ea_protect(ticket, sl_px, tp_px);
    if (cmd.empty()) return false;
    send_line(cmd);
    return true;
}

bool EaOrderVenue::take_protect_result(ProtectResult& out) {
    if (protect_events_.empty()) return false;
    out = protect_events_.front();
    protect_events_.pop_front();
    return true;
}

void EaOrderVenue::request_symbol_list() {
    want_symbol_list_ = true;
    symbol_partial_ = EaSymbolList{};
    if (client_fd_ >= 0) send_line("LIST|SYMBOLS\n");
}

bool EaOrderVenue::take_symbol_list(EaSymbolList& out) {
    if (!have_symbol_list_) return false;
    have_symbol_list_ = false;
    out = std::move(symbol_list_);
    symbol_list_ = EaSymbolList{};
    out.venue_id = venue_id_;
    out.venue_note = symbol_note_;
    if (out.ts_ns == 0) out.ts_ns = now_ns();
    return true;
}

void EaOrderVenue::accept_client() {
    if (listen_fd_ < 0) return;
    if (client_fd_ >= 0) {
        // slot taken: a SECOND EA (terminal pointing at the wrong venue port)
        // is closed right away — loud failure beats a zombie connection
#ifdef _WIN32
        SOCKET extra = accept(static_cast<SOCKET>(listen_fd_), nullptr, nullptr);
        if (extra != INVALID_SOCKET) {
            std::printf("ea executor :%u: SECOND EA rejected (port already served)\n",
                        static_cast<unsigned>(port_));
            closesocket(extra);
        }
#else
        const int extra = static_cast<int>(
            accept(static_cast<int>(listen_fd_), nullptr, nullptr));
        if (extra >= 0) {
            std::printf("ea executor :%u: SECOND EA rejected (port already served)\n",
                        static_cast<unsigned>(port_));
            ::close(extra);
        }
#endif
        return;
    }
#ifdef _WIN32
    SOCKET c = accept(static_cast<SOCKET>(listen_fd_), nullptr, nullptr);
    if (c != INVALID_SOCKET) {
        u_long nb = 1;
        ioctlsocket(c, FIONBIO, &nb);
        client_fd_ = static_cast<std::intptr_t>(c);
        authed_ = auth_token_.empty();
        auth_warned_ = false;
        need_flush_ = true;
        acc_.clear(); // never let a previous EA's partial line prefix this one
        sent_ns_.clear(); // ids from the previous EA session will never report
        spec_events_.clear(); // specs belong to the previous terminal build
        broker_specs_.clear();
        // A new client may be a different terminal/account: re-ask every
        // symbol the engine cares about after it is attached.
        for (auto& [canonical, pending] : want_spec_) {
            (void)canonical;
            pending = true;
        }
        std::printf("ea executor :%u: EA client connected\n",
                    static_cast<unsigned>(port_));
    }
#else
    const int c = static_cast<int>(
        accept(static_cast<int>(listen_fd_), nullptr, nullptr));
    if (c >= 0) {
        fcntl(c, F_SETFL, fcntl(c, F_GETFL, 0) | O_NONBLOCK);
        client_fd_ = static_cast<std::intptr_t>(c);
        authed_ = auth_token_.empty();
        auth_warned_ = false;
        need_flush_ = true;
        acc_.clear(); // never let a previous EA's partial line prefix this one
        sent_ns_.clear(); // ids from the previous EA session will never report
        spec_events_.clear(); // specs belong to the previous terminal build
        broker_specs_.clear();
        // A new client may be a different terminal/account: re-ask every
        // symbol the engine cares about after it is attached.
        for (auto& [canonical, pending] : want_spec_) {
            (void)canonical;
            pending = true;
        }
        std::printf("ea executor :%u: EA client connected\n",
                    static_cast<unsigned>(port_));
    }
#endif
}

std::uint64_t EaOrderVenue::send_order(const OrderRequest& req) {
    accept_client(); // pick up a just-attached EA without waiting a poll
    const auto id = next_id_++;
    if (!venue_native_order_type(req.type)) {
        ExecutionReport rej{};
        rej.client_order_id = id;
        std::strcpy(rej.status, "REJECTED");
        rej.avg_price = req.limit_price;
        rej.done_ns   = now_ns();
        reports_.push_back(std::move(rej));
        ++dropped_;
        return id;
    }
    // S12: once the EA has reported the broker contract spec, validate every
    // order against the real min/max/step before it hits the wire. Entries
    // also fail closed when the configured fill mode is not supported; a
    // close keeps whatever policy main selected (send_tracked falls back to
    // Auto for unsupported closes so risk can never be trapped by fill).
    char sym[sizeof(req.symbol)]{};
    std::strncpy(sym, req.symbol, sizeof(sym) - 1);
    const auto spec_it = broker_specs_.find(sym);
    if (spec_it != broker_specs_.end() && spec_it->second.valid()) {
        const SymbolSpec& sp = spec_it->second;
        const char* why = nullptr;
        if (req.qty <= 0 || req.qty < sp.min_lots)
            why = "volume below broker min";
        else if (req.qty > sp.max_lots)
            why = "volume above broker max";
        else if (sp.lot_step > 0 && req.qty % sp.lot_step != 0)
            why = "volume off broker lot step";
        else if (req.position_id == 0 && req.policy_set &&
                 req.fill_policy != FillPolicy::Auto &&
                 !sp.supports_fill(req.fill_policy))
            why = "fill mode unsupported by broker symbol";
        if (why != nullptr) {
            std::printf("ea executor :%u: SPEC reject %s %s lots=%s "
                        "min=%s max=%s step=%s\n",
                        static_cast<unsigned>(port_), sym, why,
                        lots_to_string(req.qty).c_str(),
                        lots_to_string(sp.min_lots).c_str(),
                        lots_to_string(sp.max_lots).c_str(),
                        lots_to_string(sp.lot_step).c_str());
            ExecutionReport rej{};
            rej.client_order_id = id;
            std::strncpy(rej.status, "REJECTED", sizeof(rej.status) - 1);
            rej.avg_price = req.limit_price;
            rej.done_ns   = now_ns();
            reports_.push_back(std::move(rej));
            ++dropped_;
            return id;
        }
    }
    if (client_fd_ < 0) {
        // No EA attached: reject immediately so the keeper clears pending.
        ExecutionReport rej{};
        rej.client_order_id = id;
        std::strncpy(rej.status, "REJECTED", sizeof(rej.status) - 1);
        rej.avg_price  = req.limit_price;
        rej.done_ns    = now_ns();
        reports_.push_back(std::move(rej));
        ++dropped_;
        return id;
    }
    // R-04: using AUTH token-only (HMAC rejected - local EA can read secrets)
    // Broker terminals quote the instrument under their own wire name. The
    // ORDER frame must carry it too: MT4 rejects a chart-symbol mismatch,
    // MT5 ignores the field. Engine bookkeeping stays canonical.
    OrderRequest wire_req = req;
    const std::string wire = audit_wire_symbol(std::string(req.symbol));
    if (!wire.empty() && wire != req.symbol) {
        std::snprintf(wire_req.symbol, sizeof(wire_req.symbol), "%s",
                      wire.c_str());
    }
    const std::string cmd = build_ea_command(wire_req, id);
    if (!send_all(client_fd_, cmd)) {
        // Peer vanished mid-send: disconnect; reject to keep books consistent.
        close_socket(client_fd_);
        client_fd_ = -1;
        acc_.clear(); // partial line belongs to the dead peer, not the next EA
        authed_ = auth_token_.empty();
        ExecutionReport rej{};
        rej.client_order_id = id;
        std::strncpy(rej.status, "REJECTED", sizeof(rej.status) - 1);
        rej.avg_price  = req.limit_price;
        rej.done_ns    = now_ns();
        reports_.push_back(std::move(rej));
        ++dropped_;
        return id;
    }
    // Phase 0 Execution Control: timestamp the successful send; poll_report()
    // turns the first REPORT for this id into rep.latency_ns.
    sent_ns_[id] = now_ns();
    return id;
}

std::optional<ExecutionReport> EaOrderVenue::poll_report() {
    accept_client();
    if (need_flush_ && client_fd_ >= 0) {
        for (const auto& kv : want_)
            if (kv.second) send_line("AUDIT|" + kv.first + "\n");
        // A symbol-list request made while the EA was offline is replayed here
        // so the UI gets a live list as soon as the terminal reattaches.
        if (want_symbol_list_) send_line("LIST|SYMBOLS\n");
        need_flush_ = false;
    }
    flush_spec_requests();

    // R-14: token bucket on REPORT delivery. AUDIT/POS traffic is tiny and
    // stays in acc_ until the next window; reports are never dropped.
    const Nanos rate_now = now_ns();
    if (report_budget_per_sec_ > 0 &&
        (report_budget_ns_ == 0 ||
         rate_now - report_budget_ns_ >= 1000000000LL)) {
        report_budget_ = report_budget_per_sec_;
        report_budget_ns_ = rate_now;
    }
    if (report_budget_per_sec_ > 0 && report_budget_ <= 0) {
        ++rate_limited_polls_;
        return std::nullopt;
    }

    // Drain socket -> lines -> parsed reports.
    char buf[2048];
    while (reports_.size() < kMaxReportsPerPoll) {
        if (client_fd_ < 0) break;
#ifdef _WIN32
        const int n = ::recv(static_cast<SOCKET>(client_fd_), buf, sizeof(buf), 0);
#else
        const auto n = ::recv(static_cast<int>(client_fd_), buf, sizeof(buf), 0);
#endif
        if (n == 0) { // EA closed the connection
            std::printf("ea executor :%u: EA client disconnected\n",
                        static_cast<unsigned>(port_));
            close_socket(client_fd_);
            client_fd_ = -1;
            acc_.clear();
            break;
        }
        if (n < 0) {
            // not merely would-block: a reset/aborted peer (EA crash, terminal
            // restart) must free the slot or the venue goes deaf forever
#ifdef _WIN32
            const int err = WSAGetLastError();
            if (err != WSAEWOULDBLOCK && err != WSAEINPROGRESS) {
                std::printf("ea executor :%u: EA connection lost (err %d)\n",
                            static_cast<unsigned>(port_), err);
                close_socket(client_fd_);
                client_fd_ = -1;
                acc_.clear();
                break;
            }
#else
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                std::printf("ea executor :%u: EA connection lost (err %d)\n",
                            static_cast<unsigned>(port_), errno);
                close_socket(client_fd_);
                client_fd_ = -1;
                acc_.clear();
                break;
            }
#endif
            break; // would-block — nothing more this poll
        }
        acc_.append(buf, static_cast<std::size_t>(n));

        std::size_t start = 0;
        while (true) {
            const std::size_t nl = acc_.find('\n', start);
            if (nl == std::string::npos) break;
            std::string line = acc_.substr(start, nl - start);
            start = nl + 1;
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;
            if (line.rfind("AUTH|", 0) == 0) {
                if (ea_auth_matches(auth_token_, line)) { authed_ = true; }
                else { close_socket(client_fd_); client_fd_ = -1; acc_.clear(); }
                continue;
            }
            if (!authed_) {
                if (!auth_warned_) {
                    auth_warned_ = true;
                    std::printf("ea executor :%u: unauthenticated traffic dropped | ",
                                static_cast<unsigned>(port_));
                }
                continue;
            }
            if (line.rfind("AUDIT|", 0) == 0) {
                // ground truth from the terminal: its real open positions —
                // settles any engine-books vs MT5 discrepancy immediately
                std::printf("ea audit :%u %s\n",
                            static_cast<unsigned>(port_), line.c_str() + 6);
                TerminalSnapshot count_only_snap{};
                if (parse_ea_audit_end(line, count_only_snap)) {
                    snapshots_[count_only_snap.symbol] = std::move(count_only_snap);
                }
                continue;
            }
            if (line.rfind("AUDITEND|", 0) == 0) {
                TerminalSnapshot snap{};
                if (parse_ea_audit_end(line, snap)) {
                    const auto pit = partial_.find(snap.symbol);
                    if (pit != partial_.end()) snap.tickets = pit->second.tickets;
                    partial_.erase(snap.symbol);
                    snapshots_[snap.symbol] = std::move(snap);
                }
                continue;
            }
            if (line.rfind("POS|", 0) == 0) {
                TerminalTicket t{};
                std::string sym;
                if (parse_ea_position(line, t, sym)) partial_[sym].tickets.push_back(t);
                continue;
            }
            if (line.rfind("SYMBOLEND|", 0) == 0) {
                std::size_t count = 0;
                if (parse_ea_symbol_end(line, count)) {
                    // Trust the sealed count over the accumulation: a truncated
                    // or interleaved reply must not look like a shorter list.
                    if (symbol_partial_.symbols.size() != count)
                        std::printf("ea symbols :%u count mismatch (got %zu, "
                                    "EA said %zu)\n",
                                    static_cast<unsigned>(port_),
                                    symbol_partial_.symbols.size(), count);
                    symbol_partial_.complete = true;
                    symbol_partial_.venue_id = venue_id_;
                    symbol_partial_.ts_ns    = now_ns();
                    symbol_list_   = std::move(symbol_partial_);
                    symbol_partial_ = EaSymbolList{};
                    have_symbol_list_ = true;
                    want_symbol_list_ = false;
                    std::printf("ea symbols :%u %zu name(s) from %s\n",
                                static_cast<unsigned>(port_),
                                symbol_list_.symbols.size(),
                                symbol_note_.empty() ? "terminal"
                                                     : symbol_note_.c_str());
                } else {
                    std::printf("ea symbols :%u malformed SYMBOLEND\n",
                                static_cast<unsigned>(port_));
                }
                continue;
            }
            if (line.rfind("SYMBOL|", 0) == 0) {
                std::string name;
                if (parse_ea_symbol_line(line, name)) {
                    if (symbol_partial_.symbols.size() < kEaSymbolListMax)
                        symbol_partial_.symbols.push_back(std::move(name));
                } else {
                    std::printf("ea symbols :%u malformed name line\n",
                                static_cast<unsigned>(port_));
                }
                continue;
            }
            if (line.rfind("SPEC|", 0) == 0) {
                SymbolSpec spec{};
                if (parse_ea_symbol_spec(line, spec)) {
                    const std::string wire(spec.symbol);
                    const std::string canonical = audit_canonical_symbol(wire);
                    if (canonical.size() >= sizeof(spec.symbol)) {
                        std::printf("ea spec :%u malformed canonical symbol\n",
                                    static_cast<unsigned>(port_));
                        continue;
                    }
                    std::strncpy(spec.symbol, canonical.c_str(),
                                 sizeof(spec.symbol) - 1);
                    spec.symbol[sizeof(spec.symbol) - 1] = '\0';
                    spec.venue_id = venue_id_;
                    std::printf(
                        "ea spec :%u %s digits=%d point=%s min=%s max=%s "
                        "step=%s stops=%d freeze=%d fills=0x%x\n",
                        static_cast<unsigned>(port_), spec.symbol,
                        spec.digits, px_to_string(spec.point).c_str(),
                        lots_to_string(spec.min_lots).c_str(),
                        lots_to_string(spec.max_lots).c_str(),
                        lots_to_string(spec.lot_step).c_str(),
                        spec.stops_points, spec.freeze_points,
                        static_cast<unsigned>(spec.fill_modes));
                    broker_specs_[canonical] = spec;
                    if (spec_events_.size() >= 64) spec_events_.pop_front();
                    spec_events_.push_back(spec);
                } else {
                    std::printf("ea spec :%u malformed line\n",
                                static_cast<unsigned>(port_));
                }
                continue;
            }
            if (line.rfind("SPECERR|", 0) == 0) {
                std::printf("ea spec :%u error %s\n",
                            static_cast<unsigned>(port_), line.c_str() + 8);
                continue;
            }
            if (line.rfind("PROTECTED|", 0) == 0 ||
                line.rfind("PROTECTFAIL|", 0) == 0) {
                ProtectResult pr{};
                if (parse_ea_protect_result(line, pr)) {
                    pr.venue_id = venue_id_;
                    if (protect_events_.size() >= 64) protect_events_.pop_front();
                    protect_events_.push_back(pr);
                } else {
                    std::printf("ea protect :%u malformed line\n",
                                static_cast<unsigned>(port_));
                }
                continue;
            }
            ExecutionReport rep;
            if (parse_ea_report(line, rep)) {
                const auto sit = sent_ns_.find(rep.client_order_id);
                if (sit != sent_ns_.end()) {
                    rep.latency_ns = static_cast<Nanos>(now_ns() - sit->second);
                    if (std::strcmp(rep.status, "FILLED") == 0 ||
                        std::strcmp(rep.status, "REJECTED") == 0)
                        sent_ns_.erase(sit);
                }
                reports_.push_back(std::move(rep));
            }
        }
        acc_.erase(0, start);
        if (acc_.size() > kAccLimit) acc_.clear();
    }
    if (reports_.empty()) return std::nullopt;

    ExecutionReport out = std::move(reports_.front());
    reports_.pop_front();
    if (report_budget_per_sec_ > 0) --report_budget_;
    return out;
}

} // namespace hft