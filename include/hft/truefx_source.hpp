#pragma once
// TrueFX Market Data Web API adapter — FREE live FX tick feed (indicative,
// aggregated from 250+ banks via Integral OCX). Used as an INDEPENDENT fast
// leg for testing (hftfeed replacement while it is pending).
//
// Wire facts (verified live 2026-11-20 + TFX R package reference):
//   - HTTPS only: http://webrates.truefx.com 301-redirects to https :443
//   - URL: /rates/connect.html?f=csv&c=EUR/USD[&u=user&p=pass&q=f]
//     anonymous requests WORK (no credentials needed for testing);
//     registered accounts get full session quality (u/p params)
//   - CSV response, one line per pair, 9 comma-separated fields:
//       Symbol, TimeStamp(Unix ms), BidBigFigure, BidPip,
//       OfferBigFigure, OfferPip, High, Low, Open
//     price = digit-concatenation(BigFigure, Pip):
//       "1.09"+"674" -> 1.09674  (consistent for any split)
//   - poll-based: each GET returns the current snapshot; one persistent
//     TLS connection is reused across polls (HTTP/1.1 keep-alive)
#include "market_data.hpp"
#include "tls_socket.hpp"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace hft {

// Parse one TrueFX CSV line (EXACT Px via concatenation + parse_px).
// Returns false when the line is not a rates line (errors, empty, other pair).
bool parse_truefx_csv(const std::string& line, std::string& symbol_out,
                      Px& bid, Px& ask, Nanos& ts_ms);

struct TrueFxConfig {
    std::string   host             = "webrates.truefx.com";
    std::uint16_t port             = 443;        // TLS (http 301s here)
    std::string   pair             = "EUR/USD";  // legacy single pair
    std::string   symbol_name      = "EURUSD";   // legacy single name
    std::string   user;                          // optional (anonymous works)
    std::string   password;                      // env TRUEFX_PASSWORD
    std::string   quality          = "f";        // f = fast updates
    int           poll_interval_ms = 250;
    // Multi-pair subscription: (query pair "EUR/USD", TickData.symbol name).
    std::vector<std::pair<std::string, std::string>> pairs;
};

class TrueFxSource final : public IMarketDataSource {
public:
    TrueFxSource(TrueFxConfig cfg, std::uint32_t venue_id);
    ~TrueFxSource() override;
    TrueFxSource(const TrueFxSource&)            = delete;
    TrueFxSource& operator=(const TrueFxSource&) = delete;

    std::size_t poll(TickBuffer& sink) override;

    std::uint64_t polls()     const noexcept { return polls_; }
    std::uint64_t rates_rx()  const noexcept { return rates_rx_; }
    const std::string& last_error() const noexcept { return last_error_; }

private:
    bool ensure_connected();
    std::string build_path() const;

    TrueFxConfig cfg_;
    std::uint32_t venue_id_    = 0;
    std::uint64_t polls_       = 0;
    std::uint64_t rates_rx_    = 0;
    Nanos         next_poll_   = 0;
    std::string   last_error_;

    TlsSocket*    tls_         = nullptr;
    bool          connected_   = false;
    std::string   http_buf_;   // partial HTTP response accumulator
    std::unordered_map<std::string, Nanos> last_ts_by_pair_; // dup suppression
};

} // namespace hft
