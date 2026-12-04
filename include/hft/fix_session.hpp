#pragma once
// FIX 4.4 session layer for HFTFeed-style Top-of-Book (Level 1) feeds.
//
// Wire facts (hftfeed.com docs, verified 2026-11-20):
//   - plain TCP fix-server.hftfeed.com:9030/9031, no TLS
//   - TargetCompID 56=FixServer, TargetSubID 57=QUOTE, SenderSubID 50=QUOTE
//   - Logon 35=A must be the first message (98=0, 108=5..60, 141=Y resets
//     both sequence numbers on every logon)
//   - MarketDataRequest is 35=V: 263=1 subscribe, 264=1 top of book (L1),
//     267=2 with 269=0 bid and 269=1 ask, 146=1, 55= numeric symbol key
//   - only 35=W snapshots (no 35=X incremental); each snapshot replaces the
//     previous book; entries carry 269/270/271/272/273
//   - heartbeats: send 35=0 after HeartBtInt silence; echo 112 on
//     TestRequest 35=1; server closes after 2 intervals of silence
//   - limits: 1 session/account, 64 subscriptions, 50 msgs/sec, 4096-byte max
#include "market_data.hpp"
#include "order_book.hpp"
#include "fix_log.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace hft {

// --- inbound sequence tracking (FIX 34=) --------------------------------------
// Classifies each inbound message: in-order, GAP (jump ahead -> ResendRequest
// for the missing range), or DUPLICATE (retransmission -> drop).
enum class SeqEvent : std::uint8_t { Ok, Gap, Duplicate };

class FixSeqTracker {
public:
    void reset(std::int64_t next = 1) noexcept { expected_ = next; }

    SeqEvent on_seq(std::int64_t seq) noexcept {
        if (seq < expected_) return SeqEvent::Duplicate;
        if (seq > expected_) {
            gap_from_ = expected_;
            gap_to_   = seq - 1;
            expected_ = seq + 1;
            return SeqEvent::Gap;
        }
        ++expected_;
        return SeqEvent::Ok;
    }

    std::int64_t expected()  const noexcept { return expected_; }
    std::int64_t gap_from()  const noexcept { return gap_from_; }
    std::int64_t gap_to()    const noexcept { return gap_to_; }

private:
    std::int64_t expected_  = 1;
    std::int64_t gap_from_  = 0;
    std::int64_t gap_to_    = 0;
};

// --- wire codec -------------------------------------------------------------
class FixCodec {
public:
    // Assembles a complete frame: computes 9= BodyLength and 10= checksum.
    // Parameter fields must not include 8/9/10.
    static std::string encode_frame(const std::string& begin,
                                    const std::vector<std::string>& fields);

    // Stream reassembler: feed raw TCP bytes; complete checksum-verified
    // frames are appended to out. Corrupt frames are dropped (resync).
    std::size_t extract_frames(const char* data, std::size_t len,
                               std::vector<std::string>& out);

    std::size_t buffered() const noexcept { return buf_.size(); }

    // Drop partial bytes from a dead connection. Must be called on every
    // disconnect: a stale tail would prefix the next session's stream and
    // corrupt (checksum-fail) the first frames until it resyncs away.
    void reset() noexcept { buf_.clear(); }

private:
    std::string buf_;
};

// --- session configuration ---------------------------------------------------
struct FixSessionConfig {
    std::string   host           = "fix-server.hftfeed.com";
    std::uint16_t port           = 9030;
    std::string   begin_string   = "FIX.4.4";
    std::string   sender_comp_id;                // 49= assigned by the venue
    std::string   sender_sub_id   = "QUOTE";     // 50=
    std::string   target_comp_id  = "FixServer"; // 56=
    std::string   target_sub_id   = "QUOTE";     // 57=
    std::string   username;                      // 553= portal e-mail / trader login
    std::string   password;                      // 554= NEVER stored in config files
    // S24: TLS transport (FixSessionConfig.ssl + version). log_prefix enables
    // <prefix>.messages.current.log / <prefix>.event.current.log; fields 554
    // and 925 are always redacted there.
    bool          ssl            = false;
    std::string   tls_version    = "TLS12";      // TLS12/TLS11/TLS/SSL3
    std::string   log_prefix;                    // empty = FIX logs off
    int           heart_bt_int    = 30;          // 108= clamped to 5..60 by hftfeed
    // cTrader FIX API requires MDUpdateType 265=1 (only incremental refresh
    // is supported); hftfeed rejects unknown tags — keep it opt-in.
    bool          md_update_type_incremental = false;
    // Symbols per MarketDataRequest: cServer silently drops oversized 146=N
    // lists — symbol discovery uses small chunks (e.g. 20).
    int           md_chunk_size = 100;
    // R-08: wait for a ResendRequest answer before dropping the missing depth
    // levels and rebuilding the book from a fresh subscribe (ms).
    int           gap_timeout_ms = 2000;
    // cTrader Security List (35=x/35=y): request the full symbol directory
    // after logon. Populates name_by_key_ with official id->name map.
    bool          cfix_security_list = false;
    // Multi-symbol subscription: (wire key on 55=, TickData.symbol name).
    // Empty -> use the single-symbol constructor arguments below.
    std::vector<std::pair<std::string, std::string>> symbols;
};

// Parsed cTrader Security List (FIX 35=y) header fields plus the repeating
// 55/1007/1008 group. Kept free-standing so it is unit-testable without a
// socket (F2-M2). Pointers may be null when the caller only needs the header.
struct SecurityListParse {
    std::string security_req_id;      // 320
    std::string security_resp_id;     // 322
    int         request_result = -1;  // 560 (0 = ok)
    int         no_related_sym = 0;   // 146
    // Repeating group, in wire order, de-duplicated by SecurityID (55) keeping
    // the first occurrence: (id, name). name may be empty if 1007 was absent.
    std::vector<std::pair<std::string, std::string>> entries;
};

// Single-pass parse of a 35=y Security List frame body. Accepts the raw frame
// (SOH separated, may include 8=/9=/35= header). Returns true when the frame
// is a well-formed Security List with result==0 and at least one entry; the
// header fields are always filled for diagnostics. No allocation per tag.
bool parse_security_list(const std::string& frame, SecurityListParse* out);

// --- market data session ------------------------------------------------------
// State machine: Disconnected -> connect+logon -> LogonSent -> SecurityListSent
// (optional) -> Subscribed (35=W snapshots into the TickBuffer; heartbeats).
// Reconnects with a short backoff after any failure or 35=5 logout.
class TlsSocket; // S24: TLS transport lives in tls_socket.hpp (mbedTLS backend)
class FixMarketDataSession final : public IMarketDataSource {
public:
    // venue_id: TickData.venue_id; symbol key ("1013") gets mapped to
    // symbol_name ("EURUSD") in TickData.symbol so strategies match. The
    // single-symbol args default to "" when cfg.symbols (multi) is set.
    FixMarketDataSession(FixSessionConfig cfg, std::uint32_t venue_id,
                         std::string symbol_key = "", std::string symbol_name = "");
    ~FixMarketDataSession() override;
    FixMarketDataSession(const FixMarketDataSession&)            = delete;
    FixMarketDataSession& operator=(const FixMarketDataSession&) = delete;

    std::size_t poll(TickBuffer& sink) override;

    bool          subscribed() const noexcept { return state_ == State::Subscribed; }
    // Wire-key -> symbol-name pairs actually subscribed (55= on the wire).
    // The UI symbol picker uses this for FIX venues: cTrader/cFIX have no EA
    // to answer LIST|SYMBOLS, so the subscription list is the live symbol set.
    // After Security List (35=y) discovery, this returns the official id->name map.
    const std::vector<std::pair<std::string, std::string>>&
    subscribed_symbols() const noexcept { return subscribed_symbols_; }
    std::uint64_t frames_rx() const noexcept { return frames_rx_; }
    std::uint64_t snaps_rx() const noexcept { return snaps_rx_; }
    std::uint64_t gaps() const noexcept { return gaps_; }
    std::uint64_t dupes() const noexcept { return dupes_; }
    std::uint64_t gap_resyncs() const noexcept { return gap_resyncs_; }

    // Process-wide totals for the metrics endpoint.
    static std::uint64_t total_gaps() noexcept;
    static std::uint64_t total_gap_resyncs() noexcept;

private:
    enum class State { Disconnected, LogonSent, SecurityListSent, Subscribed };

    std::vector<std::string> header(const char* msg_type); // 35/34/49/50/52/56/57
    void connect_and_logon();
    void request_security_list();
    void subscribe();
    void send_frame(std::vector<std::string> fields);
    void handle_frame(const std::string& frame, TickBuffer& sink);
    void close_socket(Nanos retry_delay_ns = 0);
    std::string fix_timestamp() const; // 52= "YYYYMMDD-HH:MM:SS.mmm" (UTC)

    FixSessionConfig    cfg_;
    std::uint32_t       venue_id_;
    std::string         symbol_key_;             // single-symbol fallback
    std::string         symbol_name_;
    std::unordered_map<std::string, std::string> name_by_key_; // multi-symbol
    std::unordered_map<std::string, OrderBook<>>  books_;        // wire key -> L2
    std::vector<std::pair<std::string, std::string>> subscribed_symbols_; // official id->name after Security List
    bool          gap_waiting_ = false;
    Nanos         gap_deadline_ns_ = 0;
    std::int64_t        out_seq_ = 1;   // 34= (141=Y resets both sides at logon)
    int                 md_req_seq_ = 0;
    int                 sl_req_seq_ = 0;   // 320= SecurityReqID for 35=x
    std::uint64_t       frames_rx_ = 0;
    std::uint64_t       snaps_rx_  = 0;
    std::uint64_t       gaps_      = 0;
    std::uint64_t       gap_resyncs_ = 0;
    std::uint64_t       dupes_     = 0;
    std::intptr_t       sock_ = -1;
    std::unique_ptr<TlsSocket> tls_; // S24: non-null when cfg_.ssl
    FixLog              log_;       // S24: per-session message/event logs
    bool connected() const noexcept; // raw socket OR TLS transport
    State               state_ = State::Disconnected;
    Nanos               last_rx_ns_ = 0;
    Nanos               last_tx_ns_ = 0;
    Nanos               next_retry_ns_ = 0;
    FixCodec            codec_;
    FixSeqTracker       in_seq_;
    FixMarketDataParser parser_;
};

} // namespace hft
