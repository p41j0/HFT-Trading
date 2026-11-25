#include "hft/fix_order_session.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <thread>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")
#endif
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace hft {
namespace {

#ifdef _WIN32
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

constexpr char SOH = '\x01';

#ifdef HFT_FIX_DEBUG
#define FLOG(...) do { std::fprintf(stderr, __VA_ARGS__); } while (0)
#else
#define FLOG(...)
#endif

} // namespace

std::string fix_timestamp_utc() {
    const std::time_t t = std::time(nullptr);
    std::tm           gm{};
#ifdef _WIN32
    gmtime_s(&gm, &t);
#else
    gmtime_r(&t, &gm);
#endif
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d%02d%02d-%02d:%02d:%02d",
                  gm.tm_year + 1900, gm.tm_mon + 1, gm.tm_mday, gm.tm_hour,
                  gm.tm_min, gm.tm_sec);
    return buf;
}

std::vector<std::string> build_new_order_single(std::uint64_t cl_ord_id,
                                                const std::string& symbol,
                                                Side side, Lots qty_micro,
                                                std::uint64_t position_id,
                                                bool volume_in_units,
                                                bool omit_time_in_force,
                                                bool omit_handl_inst) {
    std::vector<std::string> f;
    f.push_back("35=D");
    f.push_back("11=" + std::to_string(cl_ord_id)); // ClOrdID
    if (!omit_handl_inst)
        f.push_back("21=1");                        // HandlInst (generic FIX; cFIX rejects it)
    f.push_back("55=" + symbol);                    // Symbol
    f.push_back(side == Side::Buy ? "54=1" : "54=2");
    f.push_back("60=" + fix_timestamp_utc());       // TransactTime (required)
    char qs[32];
    if (volume_in_units) {
        // cFIX: 38 in base-currency units — 1 micro-lot (0.01 lot) = 1000
        std::snprintf(qs, sizeof(qs), "%lld",
                      static_cast<long long>(qty_micro * 1000)); // EXACT
    } else {
        std::snprintf(qs, sizeof(qs), "%.2f",
                      static_cast<double>(qty_micro) / LOT_SCALE); // lots
    }
    f.push_back(std::string("38=") + qs);           // OrderQty
    f.push_back("40=1");                            // OrdType: Market
    if (position_id != 0)
        f.push_back("721=" + std::to_string(position_id)); // close this position
    if (!omit_time_in_force)
        f.push_back("59=4");                        // TimeInForce: FOK (generic FIX)
    return f;
}

bool parse_execution_report_44(const std::string& frame, ExecutionReport& out,
                               bool volume_in_units) {
    // Confirm 35=8 and collect the tags we map onto ExecutionReport.
    char   msg_type = '?';
    std::string cl_ord_id, exec_type, ord_status, cum_qty, avg_px, text, pos_id;
    std::size_t p = 0;
    while (p < frame.size()) {
        const std::size_t eq = frame.find('=', p);
        if (eq == std::string::npos) break;
        const std::size_t soh = frame.find(SOH, eq + 1);
        if (soh == std::string::npos) break;
        const std::string tag = frame.substr(p, eq - p);
        const std::string val = frame.substr(eq + 1, soh - eq - 1);
        if (tag == "35" && !val.empty()) msg_type = val[0];
        else if (tag == "11") cl_ord_id = val;
        else if (tag == "150") exec_type = val;
        else if (tag == "39") ord_status = val;
        else if (tag == "14") cum_qty = val;
        else if (tag == "6") avg_px = val;
        else if (tag == "58") text = val;
        else if (tag == "721") pos_id = val;
        p = soh + 1;
    }
    if (msg_type != '8') return false;

    out.client_order_id = std::strtoull(cl_ord_id.c_str(), nullptr, 10);
    out.done_ns         = now_ns();
    // 150 ExecType: 0=New, 1=Partial fill, 2=Fill, 4=Canceled, 8=Rejected,
    // F=Trade. ExecType=F fires for EVERY fill — OrdStatus 39=2 (Filled)
    // distinguishes the terminal one from partials.
    if (exec_type == "8")
        std::snprintf(out.status, sizeof(out.status), "REJECTED");
    else if (exec_type == "4" || exec_type == "C")
        std::snprintf(out.status, sizeof(out.status), "CANCELED");
    else if (ord_status == "2" || exec_type == "2")
        std::snprintf(out.status, sizeof(out.status), "FILLED");
    else if (exec_type == "1" || exec_type == "F")
        std::snprintf(out.status, sizeof(out.status), "PARTIAL_FILL");
    else
        std::snprintf(out.status, sizeof(out.status), "NEW");
    // CumQty (14) -> micro-lots, EXACT in both venue conventions
    if (volume_in_units)
        out.filled_qty = std::strtoll(cum_qty.c_str(), nullptr, 10) / 1000;
    else
        out.filled_qty = parse_px(cum_qty) / (PX_SCALE / LOT_SCALE);
    out.avg_price  = parse_px(avg_px);
    out.cumulative = true; // FIX tag 14 is CumQty per ClOrdID
    out.position_id = std::strtoull(pos_id.c_str(), nullptr, 10);
    return true;
}

FixOrderSession::FixOrderSession(FixOrderVenueConfig cfg) : cfg_(std::move(cfg)) {
#ifdef _WIN32
    wsa();
#endif
    if (cfg_.heart_bt_int < 5) cfg_.heart_bt_int = 5;
    if (cfg_.heart_bt_int > 60) cfg_.heart_bt_int = 60;
}

FixOrderSession::~FixOrderSession() { close_socket(); }

std::string FixOrderSession::fix_timestamp() { return fix_timestamp_utc(); }

void FixOrderSession::close_socket(Nanos retry_delay_ns) {
#ifdef _WIN32
    if (sock_ >= 0) closesocket(static_cast<SOCKET>(sock_));
#else
    if (sock_ >= 0) ::close(static_cast<int>(sock_));
#endif
    sock_   = -1;
    state_  = State::Disconnected;
    codec_.reset();   // stale partial-frame bytes must not prefix the next session
    in_seq_.reset(1); // 141=Y: the next logon restarts inbound numbering at 34=1
    next_retry_ns_ = retry_delay_ns > 0 ? now_ns() + retry_delay_ns : 0;
}

std::vector<std::string> FixOrderSession::header(const char* msg_type) {
    return {"35=" + std::string(msg_type),
            "34=" + std::to_string(out_seq_++),
            "49=" + cfg_.sender_comp_id,
            "50=" + cfg_.sender_sub_id,
            "52=" + fix_timestamp(),
            "56=" + cfg_.target_comp_id,
            "57=" + cfg_.target_sub_id};
}

void FixOrderSession::send_frame(std::vector<std::string> fields) {
    if (sock_ < 0) return;
    const std::string wire = FixCodec::encode_frame(cfg_.begin_string, fields);
#ifdef _WIN32
    const int n = ::send(static_cast<SOCKET>(sock_), wire.c_str(),
                         static_cast<int>(wire.size()), 0);
#else
    const auto n = ::send(static_cast<int>(sock_), wire.c_str(), wire.size(),
                          MSG_NOSIGNAL);
#endif
    last_tx_ns_ = now_ns();
#ifdef _WIN32
    if (n == SOCKET_ERROR) close_socket(5000000000LL);
#else
    if (n < 0) close_socket(5000000000LL);
#endif
}

void FixOrderSession::connect_and_logon() {
    addrinfo  hints{};
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res     = nullptr;
    char      port_s[8];
    std::snprintf(port_s, sizeof(port_s), "%u", static_cast<unsigned>(cfg_.port));
    if (getaddrinfo(cfg_.host.c_str(), port_s, &hints, &res) != 0 || !res) {
        next_retry_ns_ = now_ns() + 5000000000LL;
        return;
    }
#ifdef _WIN32
    SOCKET s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (s == INVALID_SOCKET) {
        freeaddrinfo(res);
        next_retry_ns_ = now_ns() + 5000000000LL;
        return;
    }
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    const int cr = ::connect(s, res->ai_addr, static_cast<int>(res->ai_addrlen));
    bool up = cr == 0 || WSAGetLastError() == WSAEWOULDBLOCK;
    if (up) {
        fd_set wset;
        FD_ZERO(&wset);
        FD_SET(s, &wset);
        timeval tv{5, 0};
        up = select(0, nullptr, &wset, nullptr, &tv) > 0;
    }
    if (!up) {
        closesocket(s);
        freeaddrinfo(res);
        next_retry_ns_ = now_ns() + 5000000000LL;
        return;
    }
    sock_ = static_cast<std::intptr_t>(s);
#else
    const int s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (s < 0) {
        freeaddrinfo(res);
        next_retry_ns_ = now_ns() + 5000000000LL;
        return;
    }
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
    const int cr = ::connect(s, res->ai_addr, res->ai_addrlen);
    bool up = cr == 0 || errno == EINPROGRESS;
    if (up) {
        fd_set wset;
        FD_ZERO(&wset);
        FD_SET(s, &wset);
        timeval tv{5, 0};
        up = select(s + 1, nullptr, &wset, nullptr, &tv) > 0;
    }
    if (!up) {
        ::close(s);
        freeaddrinfo(res);
        next_retry_ns_ = now_ns() + 5000000000LL;
        return;
    }
    sock_ = static_cast<std::intptr_t>(s);
#endif
    freeaddrinfo(res);

    // Fresh socket: reset per-session parsers so leftovers from the previous
    // session cannot corrupt this one.
    codec_.reset();
    in_seq_.reset(1);
    sent_ns_.clear(); // orders from the previous session will never report

    if (cfg_.password.empty())
        std::printf("fixorder: WARNING empty password for %s:%u "
                    "(set CFIXAPI_PASSWORD or the Connections window)\n",
                    cfg_.host.c_str(), static_cast<unsigned>(cfg_.port));

    // Logon — first message after connect (141=Y resets both seqnums).
    out_seq_ = 1;
    auto f   = header("A");
    f.push_back("98=0");
    f.push_back("108=" + std::to_string(cfg_.heart_bt_int));
    f.push_back("141=Y");
    f.push_back("553=" + cfg_.username);
    f.push_back("554=" + cfg_.password);
    send_frame(std::move(f));
    if (sock_ >= 0) {
        state_ = State::LogonSent;
        std::printf("fixorder: connected %s:%u - logon sent\n",
                    cfg_.host.c_str(), static_cast<unsigned>(cfg_.port));
    }
}

void FixOrderSession::handle_frame(const std::string& frame) {
    ++frames_rx_;
    last_rx_ns_ = now_ns();
#ifdef HFT_FIX_DEBUG
    {
        std::string printable = frame;
        std::replace(printable.begin(), printable.end(), '\x01', '|');
        FLOG("fixorder: RX %.*s\n",
             static_cast<int>(std::min<std::size_t>(printable.size(), 220)),
             printable.c_str());
    }
#endif

    // collect the tags we care about
    char        msg_type = '?';
    std::string test_req_id, rej_tag, text, seq_s;
    std::size_t p = 0;
    while (p < frame.size()) {
        const std::size_t eq = frame.find('=', p);
        if (eq == std::string::npos) break;
        const std::size_t soh = frame.find(SOH, eq + 1);
        if (soh == std::string::npos) break;
        const std::string tag = frame.substr(p, eq - p);
        const std::string val = frame.substr(eq + 1, soh - eq - 1);
        if (tag == "35" && !val.empty()) msg_type = val[0];
        else if (tag == "112") test_req_id = val;
        else if (tag == "371") rej_tag = val;  // RefTagID (session reject)
        else if (tag == "58") text = val;      // Text
        else if (tag == "34") seq_s = val;
        p = soh + 1;
    }
    (void)rej_tag;

    // --- inbound sequence tracking: gaps -> ResendRequest, dupes -> drop ---
    std::int64_t seq = seq_s.empty() ? -1 : std::strtoll(seq_s.c_str(), nullptr, 10);
    if (seq >= 0) {
        const SeqEvent ev = in_seq_.on_seq(seq);
        if (ev == SeqEvent::Duplicate) {
            ++dupes_;
            return;
        }
        if (ev == SeqEvent::Gap) {
            ++gaps_;
            std::printf("fixorder: seq gap %lld..%lld — ResendRequest\n",
                        static_cast<long long>(in_seq_.gap_from()),
                        static_cast<long long>(in_seq_.gap_to()));
            auto rf = header("2");
            rf.push_back("7=" + std::to_string(in_seq_.gap_from()));
            rf.push_back("16=" + std::to_string(in_seq_.gap_to()));
            send_frame(std::move(rf));
        }
    }

    switch (msg_type) {
        case 'A': // logon acknowledged
            if (seq >= 0) in_seq_.reset(seq + 1);
            state_ = State::LoggedOn;
            break;
        case '3': // SessionReject — log it loudly, the affected order died
            std::printf("fixorder: session reject tag=%s %s\n", rej_tag.c_str(),
                        text.c_str());
            break;
        case '8': { // ExecutionReport
            ExecutionReport rep{};
            if (parse_execution_report_44(frame, rep, cfg_.volume_in_units)) {
                const auto sit = sent_ns_.find(rep.client_order_id);
                if (sit != sent_ns_.end()) {
                    // Phase 0 Execution Control: send -> report latency.
                    rep.latency_ns = static_cast<Nanos>(now_ns() - sit->second);
                    if (std::strcmp(rep.status, "FILLED") == 0 ||
                        std::strcmp(rep.status, "REJECTED") == 0)
                        sent_ns_.erase(sit);
                }
                reports_.push_back(rep);
                std::printf("fixorder: exec report %s id=%llu pos=%llu\n",
                            rep.status,
                            static_cast<unsigned long long>(rep.client_order_id),
                            static_cast<unsigned long long>(rep.position_id));
            }
            break;
        }
        case 'j': // BusinessMessageReject — e.g. NOT_ENOUGH_MONEY
            std::printf("fixorder: business reject %s\n", text.c_str());
            break;
        case '1': { // TestRequest — echo tag 112 in a Heartbeat
            auto f = header("0");
            if (!test_req_id.empty()) f.push_back("112=" + test_req_id);
            send_frame(std::move(f));
            break;
        }
        case '5': // logout
            std::printf("fixorder: logout %s\n", text.c_str());
            close_socket(5000000000LL);
            break;
        case '0': // heartbeat
        default:  break;
    }
}

void FixOrderSession::drain_socket() {
    if (sock_ < 0) return;
    char                     buf[4096];
    std::vector<std::string> frames;
    for (int i = 0; i < 16; ++i) {
#ifdef _WIN32
        const int n = ::recv(static_cast<SOCKET>(sock_), buf, sizeof(buf), 0);
        const int err = n < 0 ? WSAGetLastError() : 0;
        const bool would_block = err == WSAEWOULDBLOCK || err == WSAEINTR;
#else
        const auto n = ::recv(static_cast<int>(sock_), buf, sizeof(buf), 0);
        const int err = n < 0 ? errno : 0;
        const bool would_block = err == EWOULDBLOCK || err == EAGAIN || err == EINTR;
#endif
        if (n == 0) {
            // Peer FIN — close now so the next send_order() reconnects
            // instead of writing into a half-closed socket forever.
            std::printf("fixorder: peer closed %s:%u - reconnect in 2s\n",
                        cfg_.host.c_str(), static_cast<unsigned>(cfg_.port));
            close_socket(2000000000LL);
            break;
        }
        if (n < 0) {
            if (would_block) break; // no more data this poll
            std::printf("fixorder: recv error %d %s:%u - reconnect in 2s\n",
                        err, cfg_.host.c_str(), static_cast<unsigned>(cfg_.port));
            close_socket(2000000000LL);
            break;
        }
        frames.clear();
        codec_.extract_frames(buf, static_cast<std::size_t>(n), frames);
        for (const auto& f : frames) handle_frame(f);
        if (sock_ < 0) break;
    }

    // Logon ack timeout: a silent peer after our logon must not pin the
    // session in LogonSent forever — drop it and let ensure_connected retry.
    if (sock_ >= 0 && state_ == State::LogonSent &&
        now_ns() - last_tx_ns_ >= 10000000000LL) {
        std::printf("fixorder: logon ack timeout %s:%u - reconnect in 2s\n",
                    cfg_.host.c_str(), static_cast<unsigned>(cfg_.port));
        close_socket(2000000000LL);
    }

    // heartbeat after HeartBtInt of silence
    if (sock_ >= 0 && state_ == State::LoggedOn &&
        now_ns() - std::max<Nanos>(last_tx_ns_, last_rx_ns_) >=
            static_cast<Nanos>(cfg_.heart_bt_int) * 1000000000LL) {
        send_frame(header("0"));
    }
}

bool FixOrderSession::ensure_connected() {
    if (state_ == State::LoggedOn) return true;
    if (sock_ < 0) {
        if (now_ns() < next_retry_ns_) return false;
        connect_and_logon();
        if (sock_ < 0) return false;
    }
    // wait (bounded) for the logon acknowledgement
    const auto deadline = now_ns() + 2000000000LL;
    while (state_ != State::LoggedOn && now_ns() < deadline && sock_ >= 0) {
        drain_socket();
        if (state_ != State::LoggedOn)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return state_ == State::LoggedOn;
}

std::uint64_t FixOrderSession::send_order(const OrderRequest& req) {
    if (!ensure_connected()) return 0;
    const std::uint64_t id =
        req.client_order_id ? req.client_order_id : next_clordid_++;

    // resolve the wire symbol for this order (multi-symbol map)
    std::string wire = cfg_.symbol;
    if (!cfg_.symbols.empty()) {
        const std::string name(req.symbol);
        for (const auto& nw : cfg_.symbols)
            if (nw.first == name) { wire = nw.second; break; }
    }

    auto f = header("D");
    auto body = build_new_order_single(id, wire, req.side, req.qty,
                                       req.position_id, cfg_.volume_in_units,
                                       cfg_.omit_time_in_force,
                                       cfg_.omit_handl_inst);
    f.insert(f.end(), body.begin() + 1, body.end()); // skip duplicate 35=D
    sent_ns_[id] = now_ns(); // Phase 0: send -> fill REPORT latency
    send_frame(std::move(f));
    if (state_ != State::LoggedOn) {
        sent_ns_.erase(id);  // send failed mid-flight
        return 0;
    }
    return id;
}

std::optional<ExecutionReport> FixOrderSession::poll_report() {
    drain_socket();
    if (reports_.empty()) return std::nullopt;
    ExecutionReport rep = std::move(reports_.front());
    reports_.pop_front();
    return rep;
}

} // namespace hft
