#include "hft/fix_session.hpp"
#include "hft/tls_socket.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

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
#include <netinet/tcp.h>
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

std::atomic<std::uint64_t> g_fix_gaps{0};
std::atomic<std::uint64_t> g_fix_gap_resyncs{0};

} // namespace

// --- FixCodec ----------------------------------------------------------------

std::string FixCodec::encode_frame(const std::string& begin,
                                   const std::vector<std::string>& fields) {
    std::string body;
    for (const auto& f : fields) {
        body += f;
        body += SOH;
    }
    const std::string head =
        "8=" + begin + SOH + "9=" + std::to_string(body.size()) + SOH;

    std::uint32_t sum =  0;
    for (const char c : head) sum += static_cast<std::uint8_t>(c);
    for (const char c : body) sum += static_cast<std::uint8_t>(c);

    char chk[8];
    std::snprintf(chk, sizeof(chk), "%03u", sum % 256);
    return head + body + "10=" + chk + SOH;
}

std::size_t FixCodec::extract_frames(const char* data, std::size_t len,
                                     std::vector<std::string>& out) {
    buf_.append(data, len);

    // "8=FIX.4.4" + SOH = 10 bytes. hftfeed is FIX.4.4-only for now.
    constexpr const char* kBegin    = "8=FIX.4.4\x01";
    constexpr std::size_t kBeginLen = 10;

    std::size_t frames = 0;
    for (;;) {
        const std::size_t p = buf_.find(kBegin);
        if (p == std::string::npos) {
            // keep a tail that could be the start of the header
            if (buf_.size() > kBeginLen - 1)
                buf_.erase(0, buf_.size() - (kBeginLen - 1));
            break;
        }
        if (p > 0) buf_.erase(0, p); // drop garbage before the header

        if (buf_.size() < kBeginLen + 3) break; // "9=" + digit + SOH pending
        if (buf_.compare(kBeginLen, 2, "9=") != 0) {
            buf_.erase(0, 1); // not a BodyLength field — resync
            continue;
        }
        const std::size_t digits = kBeginLen + 2;
        const std::size_t soh    = buf_.find(SOH, digits);
        if (soh == std::string::npos) break;
        const std::string len_s = buf_.substr(digits, soh - digits);
        if (len_s.empty() || len_s.find_first_not_of("0123456789") != std::string::npos) {
            buf_.erase(0, 1);
            continue;
        }
        const std::size_t body_len   = static_cast<std::size_t>(std::stoul(len_s));
        const std::size_t body_start = soh + 1;
        const std::size_t frame_end  = body_start + body_len + 7; // + "10=xxx" + SOH
        if (buf_.size() < frame_end) break;                       // incomplete

        const std::string frame = buf_.substr(0, frame_end);
        std::uint32_t sum = 0; // checksum over 8=..9=..body (everything before 10=)
        for (std::size_t i = 0; i < body_start + body_len; ++i)
            sum += static_cast<std::uint8_t>(frame[i]);

        bool ok = false;
        if (frame.size() >= body_start + body_len + 7 &&
            frame.compare(body_start + body_len, 3, "10=") == 0) {
            const std::string want = frame.substr(body_start + body_len + 3, 3);
            if (want.find_first_not_of("0123456789") == std::string::npos)
                ok = static_cast<std::uint32_t>(std::stoul(want)) == sum % 256;
        }
        if (ok) {
            out.push_back(frame);
            ++frames;
        } // else: corrupt frame dropped, stream resyncs on next scan
        buf_.erase(0, frame_end);
    }
    return frames;
}

// --- FixMarketDataSession -----------------------------------------------------

FixMarketDataSession::FixMarketDataSession(FixSessionConfig cfg, std::uint32_t venue_id,
                                           std::string symbol_key, std::string symbol_name)
    : cfg_(std::move(cfg)),
      venue_id_(venue_id),
      symbol_key_(std::move(symbol_key)),
      symbol_name_(std::move(symbol_name)) {
#ifdef _WIN32
    wsa();
#endif
    if (cfg_.heart_bt_int < 5) cfg_.heart_bt_int = 5;  // hftfeed clamp
    if (cfg_.heart_bt_int > 60) cfg_.heart_bt_int = 60;
    // multi-symbol map (falls back to the single symbol when empty)
    for (const auto& kn : cfg_.symbols)
        name_by_key_[kn.first] = kn.second;
    if (name_by_key_.empty())
        name_by_key_[symbol_key_] = symbol_name_;
    log_.open(cfg_.log_prefix); // S24: per-session FIX logs (may be empty)
}

FixMarketDataSession::~FixMarketDataSession() { close_socket(); }

bool FixMarketDataSession::connected() const noexcept {
    if (cfg_.ssl) return tls_ != nullptr && tls_->ok();
    return sock_ >= 0;
}

std::uint64_t FixMarketDataSession::total_gaps() noexcept {
    return g_fix_gaps.load(std::memory_order_relaxed);
}

std::uint64_t FixMarketDataSession::total_gap_resyncs() noexcept {
    return g_fix_gap_resyncs.load(std::memory_order_relaxed);
}

std::string FixMarketDataSession::fix_timestamp() const {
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

void FixMarketDataSession::close_socket(Nanos retry_delay_ns) {
#ifdef _WIN32
    if (tls_) tls_->close();
    if (sock_ >= 0) closesocket(static_cast<SOCKET>(sock_));
#else
    if (tls_) tls_->close();
    if (sock_ >= 0) ::close(static_cast<int>(sock_));
#endif
    sock_  = -1;
    state_ = State::Disconnected;
    books_.clear();      // stale depth must not survive a reconnect
    codec_.reset();      // nor stale partial-frame bytes
    in_seq_.reset(1);    // 141=Y: the next session restarts inbound at 34=1
    gap_waiting_ = false;
    next_retry_ns_ = retry_delay_ns > 0 ? now_ns() + retry_delay_ns : 0;
}

std::vector<std::string> FixMarketDataSession::header(const char* msg_type) {
    return {"35=" + std::string(msg_type),
            "34=" + std::to_string(out_seq_++),
            "49=" + cfg_.sender_comp_id,
            "50=" + cfg_.sender_sub_id,
            "52=" + fix_timestamp(),
            "56=" + cfg_.target_comp_id,
            "57=" + cfg_.target_sub_id};
}

void FixMarketDataSession::send_frame(std::vector<std::string> fields) {
    if (!connected()) return;
    const std::string wire = FixCodec::encode_frame(cfg_.begin_string, fields);
    bool failed = false; // S24: TLS handshakes are blocking (5 s timeout)
    if (cfg_.ssl) {
        failed = !tls_->send_all(wire.c_str(), wire.size());
    } else {
#ifdef _WIN32
        const int n = send(static_cast<SOCKET>(sock_), wire.c_str(),
                           static_cast<int>(wire.size()), 0);
        failed = n == SOCKET_ERROR;
#else
        const auto n = send(static_cast<int>(sock_), wire.c_str(), wire.size(), MSG_NOSIGNAL);
        failed = n < 0;
#endif
    }
    last_tx_ns_ = now_ns();
    log_.message("OUT", wire, last_tx_ns_);
    if (failed) close_socket(5000000000LL);
}

void FixMarketDataSession::connect_and_logon() {
    // S24: TLS transport. FIX sessions over TLS wrap the same frames in
    // TlsSocket; no plain-TCP fallback is attempted when ssl is requested.
    if (cfg_.ssl) {
        TlsVersion version = TlsVersion::Tls12;
        if (cfg_.tls_version.empty() || cfg_.tls_version == "TLS12") {
            version = TlsVersion::Tls12;
        } else if (cfg_.tls_version == "TLS11") {
            version = TlsVersion::Tls11;
        } else if (cfg_.tls_version == "TLS") {
            version = TlsVersion::Tls10;
        } else if (cfg_.tls_version == "SSL3") {
            version = TlsVersion::Ssl3;
        } else {
            log_.event("TLS invalid version: " + cfg_.tls_version);
            std::printf("fixsession: invalid tls_version '%s' - reconnect in 5s\n",
                        cfg_.tls_version.c_str());
            next_retry_ns_ = now_ns() + 5000000000LL;
            return;
        }
        if (!tls_) tls_ = std::make_unique<TlsSocket>();
        std::string tls_error;
        if (!tls_->connect(cfg_.host, cfg_.port, version, &tls_error)) {
            log_.event("TLS connect failed: " + tls_error);
            std::printf("fixsession: TLS connect failed %s:%u (%s) - reconnect in 5s\n",
                        cfg_.host.c_str(), static_cast<unsigned>(cfg_.port),
                        tls_error.c_str());
            next_retry_ns_ = now_ns() + 5000000000LL;
            return;
        }
        codec_.reset();
        in_seq_.reset(1);
        gap_waiting_ = false;
        log_.event("TLS connected " + cfg_.host + ":" +
                   std::to_string(cfg_.port));
        if (cfg_.password.empty())
            std::printf("fixsession: WARNING empty password for %s:%u "
                        "(set CFIXAPI_PASSWORD or the Connections window)\n",
                        cfg_.host.c_str(), static_cast<unsigned>(cfg_.port));
        out_seq_ = 1;
        auto f   = header("A");
        f.push_back("98=0");
        f.push_back("108=" + std::to_string(cfg_.heart_bt_int));
        f.push_back("141=Y");
        if (!cfg_.username.empty()) f.push_back("553=" + cfg_.username);
        if (!cfg_.password.empty()) f.push_back("554=" + cfg_.password);
        send_frame(std::move(f));
        if (connected()) {
            state_ = State::LogonSent;
            std::printf("fixsession: TLS connected %s:%u - logon sent\n",
                        cfg_.host.c_str(), static_cast<unsigned>(cfg_.port));
        }
        return;
    }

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
    const int cr = connect(s, res->ai_addr, static_cast<int>(res->ai_addrlen));
    bool up = cr == 0 || WSAGetLastError() == WSAEWOULDBLOCK;
    if (up) {
        fd_set wset;
        FD_ZERO(&wset);
        FD_SET(s, &wset);
        timeval tv{5, 0}; // 5s connect timeout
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
    const int cr = connect(s, res->ai_addr, res->ai_addrlen);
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

    // New connection on a fresh socket: reset per-session state so leftovers
    // from the previous session cannot corrupt this one.
    codec_.reset();
    in_seq_.reset(1);
    gap_waiting_ = false;
    log_.event("TCP connected " + cfg_.host + ":" +
               std::to_string(cfg_.port));

    if (cfg_.password.empty())
        std::printf("fixsession: WARNING empty password for %s:%u "
                    "(set CFIXAPI_PASSWORD or the Connections window)\n",
                    cfg_.host.c_str(), static_cast<unsigned>(cfg_.port));

    // Logon — must be the first message within 5s of connecting; 141=Y makes
    // the server reset both sequence numbers (ours restarts at 1).
    out_seq_ = 1;
    auto f   = header("A");
    f.push_back("98=0");
    f.push_back("108=" + std::to_string(cfg_.heart_bt_int));
    f.push_back("141=Y");
    if (!cfg_.username.empty()) f.push_back("553=" + cfg_.username);
    if (!cfg_.password.empty()) f.push_back("554=" + cfg_.password);
    send_frame(std::move(f));
    if (connected()) {
        state_ = State::LogonSent;
        std::printf("fixsession: connected %s:%u - logon sent\n",
                    cfg_.host.c_str(), static_cast<unsigned>(cfg_.port));
    }
}

void FixMarketDataSession::subscribe() {
    // cServer silently drops oversized MarketDataRequests — large discovery
    // lists are split into chunks, one request each (same MDReqID counter).
    const std::size_t kChunk =
        static_cast<std::size_t>(cfg_.md_chunk_size > 0 ? cfg_.md_chunk_size : 100);
    std::size_t done = 0;
    do {
        const std::size_t batch =
            (std::min)(kChunk, cfg_.symbols.size() - done);
        auto f = header("V");
        f.push_back("262=" + std::to_string(++md_req_seq_)); // MDReqID (echoed in 35=W)
        f.push_back("263=1");                                // subscribe snapshot+updates
        f.push_back("264=1");                                // MarketDepth=1: Top of Book L1
        if (cfg_.md_update_type_incremental)
            f.push_back("265=1");                            // cFIX: incremental only
        f.push_back("267=2");                                // NoMDEntryTypes
        f.push_back("269=0");                                // bid
        f.push_back("269=1");                                // ask
        // NoRelatedSym + repeated 55= wire keys (multi-symbol)
        const bool multi = !cfg_.symbols.empty();
        f.push_back(std::string("146=") +
                    (multi ? std::to_string(batch) : std::string("1")));
        if (multi) {
            for (std::size_t i = 0; i < batch; ++i)
                f.push_back("55=" + cfg_.symbols[done + i].first);
        } else {
            f.push_back("55=" + symbol_key_); // hftfeed EURUSD=1013, cFIX EURUSD=1
        }
        send_frame(std::move(f));
        done += batch;
        std::printf("fixsession: subscribed %zu/%zu symbols\n", done,
                    cfg_.symbols.size());
    } while (done < cfg_.symbols.size());
    if (connected()) state_ = State::Subscribed;
}

void FixMarketDataSession::handle_frame(const std::string& frame, TickBuffer& sink) {
    ++frames_rx_;
    last_rx_ns_ = now_ns();

    // Light tag scan: 35 (msg type), 34 (seq), 112 (TestRequest id).
    char        msg_type    = '?';
    std::string test_req_id, seq_s;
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
        else if (tag == "34") seq_s = val;
        p = soh + 1;
    }

    // --- inbound sequence tracking: gaps -> ResendRequest, dupes -> drop ---
    std::int64_t seq = seq_s.empty() ? -1 : std::strtoll(seq_s.c_str(), nullptr, 10);
    if (seq >= 0) {
        const std::int64_t expected = in_seq_.expected();
        if (seq < expected) {
            ++dupes_;
            return;
        }
        if (seq > expected) {
            ++gaps_;
            g_fix_gaps.fetch_add(1, std::memory_order_relaxed);
            const Nanos now = now_ns();
            const int gap_ms = cfg_.gap_timeout_ms > 0 ? cfg_.gap_timeout_ms : 2000;
            if (!gap_waiting_ || now > gap_deadline_ns_) {
                gap_waiting_    = true;
                gap_deadline_ns_ = now + static_cast<Nanos>(gap_ms) * 1000000LL;
                std::printf("fixsession: seq gap %lld..%lld - ResendRequest\n",
                            static_cast<long long>(expected),
                            static_cast<long long>(seq));
                auto rf = header("2");
                rf.push_back("7=" + std::to_string(expected));
                rf.push_back("16=" + std::to_string(seq));
                send_frame(std::move(rf));
                return;
            }
            gap_waiting_ = false;
            ++gap_resyncs_;
            g_fix_gap_resyncs.fetch_add(1, std::memory_order_relaxed);
            // The missing range never arrived: levels are unrecoverable.
            books_.clear();
            std::printf("fixsession: gap resync at 34=%lld (no resend in %d ms) - depth rebuilt\n",
                        static_cast<long long>(seq), gap_ms);
            subscribe();
        } else {
            gap_waiting_ = false;
        }
        if (in_seq_.on_seq(seq) != SeqEvent::Ok) return;
    }

    switch (msg_type) {
        case 'A': // logon acknowledged -> restart inbound numbering + subscribe
            if (seq >= 0) in_seq_.reset(seq + 1);
            std::printf("fixsession: logon ack %s:%u - subscribing\n",
                        cfg_.host.c_str(), static_cast<unsigned>(cfg_.port));
            subscribe();
            break;
        case 'Y': // market data request REJECTED — server tells us why
            std::printf("fixsession: 35=Y MD REJECT | %.200s\n", frame.c_str());
            break;
        case '3': // session reject
            std::printf("fixsession: 35=3 SESSION REJECT | %.200s\n", frame.c_str());
            break;
        case 'W':
        case 'X': { // snapshot (W) / incremental refresh (X)
            static std::uint64_t dbg_quotes = 0;
            if (++dbg_quotes % 100 == 1)
                std::printf("fixsession: quote flow 35=%c count=%llu | %.80s\n",
                            msg_type,
                            static_cast<unsigned long long>(dbg_quotes),
                            frame.c_str());
            const auto r = parser_.parse(frame.data(), frame.size(), venue_id_);
            if (r.ok) {
                const auto it = name_by_key_.find(r.tick.symbol);
                if (it == name_by_key_.end()) break; // symbol we did not subscribe
                TickData t = r.tick;
                auto& book = books_[r.tick.symbol];
                for (std::size_t di = 0; di < r.depth_count; ++di)
                    book.apply(r.depth[di]);
                Px bp = 0, ap = 0;
                double bs = 0.0, as = 0.0;
                if (book.best_bid(bp, bs) && book.best_ask(ap, as)) {
                    t.bid        = bp;
                    t.ask        = ap;
                    t.bid_size   = bs;
                    t.ask_size   = as;
                    t.micro_price = book.microprice();
                    t.imbalance   = static_cast<float>(book.imbalance());
                }
                std::strncpy(t.symbol, it->second.c_str(), sizeof(t.symbol) - 1);
                t.symbol[sizeof(t.symbol) - 1] = '\0';
                sink.push(t);
                ++snaps_rx_;
            }
            break;
        }
        case '1': { // TestRequest — answer with Heartbeat echoing 112
            auto f = header("0");
            if (!test_req_id.empty()) f.push_back("112=" + test_req_id);
            send_frame(std::move(f));
            break;
        }
        case '5': // logout (rate limit / low seqnum / shutdown) — backoff retry
            std::printf("fixsession: 35=5 logout %s:%u | %.200s\n",
                        cfg_.host.c_str(), static_cast<unsigned>(cfg_.port),
                        frame.c_str());
            close_socket(5000000000LL);
            break;
        case '0': // heartbeat — keepalive only
        default:  break; // 3=reject, 2=resend, 4=gapfill ignored for MD
    }
}

std::size_t FixMarketDataSession::poll(TickBuffer& sink) {
    const std::uint64_t pushed0 = sink.pushed();

    if (!connected()) {
        if (now_ns() >= next_retry_ns_) connect_and_logon();
        return static_cast<std::size_t>(sink.pushed() - pushed0);
    }

    // Drain the socket (bounded per poll so the feed loop stays responsive).
    char                     buf[4096];
    std::vector<std::string> frames;
    for (int i = 0; i < 16; ++i) {
        int  n = 0;
        bool closed = false;
        if (cfg_.ssl) {
            n = tls_->recv(buf, sizeof(buf));
            if (n < 0) {
                std::printf("fixsession: TLS closed %s:%u - reconnect in 2s\n",
                            cfg_.host.c_str(),
                            static_cast<unsigned>(cfg_.port));
                close_socket(2000000000LL);
                closed = true;
            } else if (n == 0) {
                break; // WANT_READ: no plaintext available this poll
            }
        } else {
#ifdef _WIN32
            n = recv(static_cast<SOCKET>(sock_), buf, sizeof(buf), 0);
            const int err = n < 0 ? WSAGetLastError() : 0;
            const bool would_block = err == WSAEWOULDBLOCK || err == WSAEINTR;
#else
            const auto raw_n = recv(static_cast<int>(sock_), buf, sizeof(buf), 0);
            n = static_cast<int>(raw_n);
            const int err = n < 0 ? errno : 0;
            const bool would_block =
                err == EWOULDBLOCK || err == EAGAIN || err == EINTR;
#endif
            if (n == 0) {
                // Peer sent FIN (session logout/reject/shutdown). Without this
                // branch the socket leaks in CLOSE_WAIT and the feed never
                // reconnects even though the TCP session is dead.
                std::printf("fixsession: peer closed %s:%u - reconnect in 2s\n",
                            cfg_.host.c_str(), static_cast<unsigned>(cfg_.port));
                close_socket(2000000000LL);
                closed = true;
            } else if (n < 0) {
                if (would_block) break; // no more data this poll
                std::printf("fixsession: recv error %d %s:%u - reconnect in 2s\n",
                            err, cfg_.host.c_str(), static_cast<unsigned>(cfg_.port));
                close_socket(2000000000LL);
                closed = true;
            }
        }
        if (closed) break;
        frames.clear();
        codec_.extract_frames(buf, static_cast<std::size_t>(n), frames);
        for (const auto& f : frames) {
            log_.message("IN", f, now_ns());
            handle_frame(f, sink);
        }
        if (!connected()) break; // handle_frame may have logged us out
    }

    // Logon ack is required before subscribing; cServer rejects (and closes)
    // within 5s, so a silent peer means a half-open session -> retry.
    if (connected() && state_ == State::LogonSent &&
        now_ns() - last_tx_ns_ >= 10000000000LL) {
        std::printf("fixsession: logon ack timeout %s:%u - reconnect in 2s\n",
                    cfg_.host.c_str(), static_cast<unsigned>(cfg_.port));
        close_socket(2000000000LL);
    }

    // Heartbeat after HeartBtInt of total silence (server closes after 2
    // intervals; TestRequests are answered immediately in handle_frame).
    if (connected() && state_ == State::Subscribed &&
        now_ns() - std::max<Nanos>(last_tx_ns_, last_rx_ns_) >=
            static_cast<Nanos>(cfg_.heart_bt_int) * 1000000000LL) {
        send_frame(header("0"));
    }

    return static_cast<std::size_t>(sink.pushed() - pushed0);
}

} // namespace hft
