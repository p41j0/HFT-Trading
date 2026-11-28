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
    const std::string cmd = build_ea_command(req, id);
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
        need_flush_ = false;
    }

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