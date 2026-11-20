#include "hft/truefx_source.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cstdlib>

namespace hft {

bool parse_truefx_csv(const std::string& line, std::string& symbol_out,
                      Px& bid, Px& ask, Nanos& ts_ms) {
    // CSV: Symbol, TimeStamp(ms), BidBig, BidPip, OfferBig, OfferPip, ...
    std::string f[9];
    std::size_t count = 0, start = 0;
    while (count < 9) {
        const std::size_t comma = line.find(',', start);
        if (comma == std::string::npos) {
            f[count++] = line.substr(start);
            break;
        }
        f[count++] = line.substr(start, comma - start);
        start = comma + 1;
    }
    if (count < 9) return false; // error/short line
    if (f[0].size() < 6 || f[0].find('/') == std::string::npos)
        return false; // "EUR/USD" shape required; error lines lack it

    // EXACT price: digit-concatenation of BigFigure + Pip, then parse_px.
    // Works for any split ("1.09"+"674" and "1.096"+"74" are identical).
    const Px bid_px = parse_px(f[2] + f[3]);
    const Px ask_px = parse_px(f[4] + f[5]);
    if (bid_px <= 0 || ask_px <= 0) return false;

    symbol_out = f[0];
    ts_ms      = std::strtoll(f[1].c_str(), nullptr, 10); // Unix ms
    bid        = bid_px;
    ask        = ask_px;
    return true;
}

// --- TrueFxSource -----------------------------------------------------------

TrueFxSource::TrueFxSource(TrueFxConfig cfg, std::uint32_t venue_id)
    : cfg_(std::move(cfg)), venue_id_(venue_id), tls_(new TlsSocket) {}

TrueFxSource::~TrueFxSource() {
    tls_->close();
    delete tls_;
}

std::string TrueFxSource::build_path() const {
    // Multi-pair: c=EUR/USD,GBP/USD (pairs comma-separated, '/' -> %2F)
    std::string pairs;
    if (!cfg_.pairs.empty()) {
        for (const auto& pn : cfg_.pairs) {
            if (!pairs.empty()) pairs += ",";
            for (const char c : pn.first)
                c == '/' ? (pairs += "%2F") : (pairs += c);
        }
    } else {
        for (const char c : cfg_.pair)
            c == '/' ? (pairs += "%2F") : (pairs += c);
    }

    std::string path = "/rates/connect.html?f=csv&c=" + pairs;
    if (!cfg_.quality.empty()) path += "&q=" + cfg_.quality;
    if (!cfg_.user.empty()) {
        path += "&u=" + cfg_.user;
        if (!cfg_.password.empty()) path += "&p=" + cfg_.password;
    }
    return path;
}

bool TrueFxSource::ensure_connected() {
    if (connected_ && tls_->ok()) return true;
    tls_->close();
    http_buf_.clear();
    if (!tls_->connect(cfg_.host, cfg_.port)) {
        last_error_ = "tls connect failed";
        return false;
    }
    connected_ = true;
    return true;
}

std::size_t TrueFxSource::poll(TickBuffer& sink) {
    const Nanos now = now_ns();
    if (now < next_poll_) return 0; // respect the poll interval
    next_poll_ = now + static_cast<Nanos>(cfg_.poll_interval_ms) * 1000000LL;
    ++polls_;

    if (!ensure_connected()) return 0;

    // --- send one GET over the persistent TLS connection ---
    const std::string req = "GET " + build_path() +
                            " HTTP/1.1\r\nHost: " + cfg_.host +
                            "\r\nConnection: keep-alive\r\n\r\n";
    if (!tls_->send_all(req.data(), req.size())) {
        last_error_ = "send failed";
        tls_->close();
        connected_ = false;
        return 0;
    }

    // --- read the full response (headers + Content-Length body) ---
    const auto deadline = now_ns() + 2000000000LL;
    std::size_t header_end = std::string::npos;
    std::size_t body_needed = std::string::npos;
    for (;;) {
        header_end = http_buf_.find("\r\n\r\n");
        if (header_end != std::string::npos) {
            // locate Content-Length once headers are complete
            if (body_needed == std::string::npos) {
                const std::size_t cl = http_buf_.find("Content-Length:");
                const std::size_t cl2 = http_buf_.find("content-length:");
                const std::size_t p = std::min(cl, cl2);
                if (p != std::string::npos && p < header_end) {
                    const std::size_t vstart = http_buf_.find_first_not_of(
                        " \t", p + (cl == p ? 15 : 15));
                    const std::size_t vend = http_buf_.find("\r\n", vstart);
                    body_needed = static_cast<std::size_t>(
                        std::strtoull(http_buf_.substr(vstart, vend - vstart)
                                          .c_str(),
                                      nullptr, 10));
                } else {
                    body_needed = 0; // close-delimited body
                }
            }
            if (body_needed != std::string::npos &&
                http_buf_.size() >= header_end + 4 + body_needed)
                break; // complete response
        }
        if (now_ns() > deadline) {
            last_error_ = "http read timeout";
            tls_->close();
            connected_ = false;
            http_buf_.clear();
            return 0;
        }
        char buf[4096];
        const int n = tls_->recv(buf, sizeof(buf));
        if (n < 0) {
            last_error_ = "connection closed";
            tls_->close();
            connected_ = false;
            http_buf_.clear();
            return 0;
        }
        if (n == 0) continue; // nothing yet — poll again until deadline
        http_buf_.append(buf, static_cast<std::size_t>(n));
    }

    // --- extract the body (keep leftover bytes for the next response) ---
    const std::size_t body_start = header_end + 4;
    const std::string body =
        http_buf_.substr(body_start, std::min(body_needed, http_buf_.size() - body_start));
    http_buf_.erase(0, body_start + (body_needed == std::string::npos
                                         ? http_buf_.size() - body_start
                                         : body_needed));

    // --- parse CSV lines ---
    std::size_t pushed = 0;
    std::size_t start = 0;
    while (start < body.size()) {
        std::size_t nl = body.find('\n', start);
        if (nl == std::string::npos) nl = body.size();
        std::string line = body.substr(start, nl - start);
        start = nl + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;

        std::string symbol;
        Px bid = 0, ask = 0;
        Nanos ts_ms = 0;
        if (!parse_truefx_csv(line, symbol, bid, ask, ts_ms)) {
            last_error_ = line.substr(0, 64); // e.g. "not authorized"
            continue;
        }
        // multi-pair name lookup ("EUR/USD" -> "EURUSD")
        std::string name;
        if (!cfg_.pairs.empty()) {
            for (const auto& pn : cfg_.pairs)
                if (pn.first == symbol) { name = pn.second; break; }
        } else if (symbol == cfg_.pair) {
            name = cfg_.symbol_name;
        }
        if (name.empty()) continue; // pair we did not subscribe

        // per-pair duplicate-snapshot suppression
        Nanos& last = last_ts_by_pair_[symbol];
        if (ts_ms <= last) continue; // duplicate snapshot — skip
        last = ts_ms;

        TickData t{};
        t.venue_id       = venue_id_;
        t.receive_ts_ns  = now_ns();
        t.exchange_ts_ns = ts_ms * 1000000LL; // Unix ms -> Nanos
        std::strncpy(t.symbol, name.c_str(), sizeof(t.symbol) - 1);
        t.bid = bid;
        t.ask = ask;
        sink.push(t);
        ++pushed;
        ++rates_rx_;
    }
    return pushed;
}

} // namespace hft
