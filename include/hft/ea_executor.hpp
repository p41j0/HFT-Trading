#pragma once
// EA executor adapter — the engine→MT5/MT4 leg of the OneLeg/TwoLeg setup.
//
// The platform LISTENS on a TCP port; the MQL5 EA (MqlTradeExecutor.mq5,
// connectors/mt5/) or MQL4 EA (MqlTradeExecutor.mq4, connectors/mt4/)
// connects as a client (both socket APIs are client-only) and acts on one
// command per line:
//
//   ORDER|<id>|<BUY|SELL>|<SYMBOL>|<lots>|<close_position_ticket>
//                      |<type>|<price> (optional for LIMIT/STOP/POSTONLY)
//   e.g. ORDER|7|BUY|EURUSD|0.01|0        (market buy 0.01 lot, open)
//        ORDER|8|SELL|EURUSD|0.01|123456  (close 0.01 from position 123456)
//   ORDER|<id>|<BUY|SELL>|<SYMBOL>|<lots>|<close_position_ticket>
//         |POLICY|<magic>|<comment|->|<auto|fok|ioc|return>|<dev>|<ttl_ms>
//         [|<type>|<price>]               (S11 policy, only when configured)
//
// and answers, one report per line:
//
//   REPORT|<id>|<FILLED|PARTIAL_FILL|REJECTED>|<lots>|<price>|<position_ticket>
//          [|<position_lots>]
//   e.g. REPORT|7|FILLED|0.01|1.08456|987654321|0.01
//
// A REJECTED close with position_lots = -0.02 (parsed as -2 micro-lots) is
// the MT4 sentinel for "ticket no longer exists"; the engine drops it from
// open_pos instead of retrying close.
//
// '|' is the field separator, '\n' the terminator — same wire style as
// TcpSource/MqlPriceFeeder (FIX-ish frames, '|' as SOH substitute).
// Prices/volumes are decimal strings parsed EXACTLY via parse_px/parse_lots
// (no floats on the engine side; the EA formats with %.8f / %.2f).
//
// Order ids are engine-allocated. Orders sent while no EA client is
// attached are allocated an id and immediately reported REJECTED
// ("EA_DISCONNECTED") so PositionKeeper clears its pending state.
#include "execution.hpp"

#include <cstddef>
#include <deque>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace hft {

// Wire helpers (public for unit tests).
std::string build_ea_command(const OrderRequest& req, std::uint64_t id);
std::string build_ea_protect(std::uint64_t ticket, Px sl_px, Px tp_px);
bool parse_ea_report(const std::string& line, ExecutionReport& out);

// AUDIT snapshot lines (crash-recovery ticket list):
//   POS|<ticket>|<0=buy|1=sell>|<lots>|<price>|<symbol>
//   AUDITEND|<symbol>|<count>|<net>
bool parse_ea_position(const std::string& line, TerminalTicket& out,
                        std::string& symbol);
bool parse_ea_audit_end(const std::string& line, TerminalSnapshot& out);
bool ea_auth_matches(const std::string& expected, const std::string& line);

// S12 broker contract spec reply:
//   SPEC|<symbol>|<digits>|<point>|<min_lots>|<max_lots>|<lot_step>
//        |<stops_points>|<freeze_points>|<fok,ioc,return,boc|->
bool parse_ea_symbol_spec(const std::string& line, SymbolSpec& out);

// S8 bracket outcome reply:
//   PROTECTED|<ticket>|<sl_price>|<tp_price>
//   PROTECTFAIL|<ticket>|<err>|<sl_price>|<tp_price>
// protect_position() returning true only means the frame was written; these
// lines carry the venue's answer.
bool parse_ea_protect_result(const std::string& line, ProtectResult& out);

// Market Watch symbol list (additive; old EAs ignore LIST and answer nothing):
//   LIST|SYMBOLS          engine -> EA
//   SYMBOL|<name>         EA -> engine, one line per visible symbol
//   SYMBOLEND|<count>     EA -> engine, always sent (0 = empty list)
// EaSymbolList itself lives in execution.hpp so IOrderVenue can name it.
bool parse_ea_symbol_line(const std::string& line, std::string& out);
bool parse_ea_symbol_end(const std::string& line, std::size_t& count);

// IOrderVenue over a listener that accepts one MQL5 EA client.
class EaOrderVenue final : public IOrderVenue {
public:
    // id_base separates per-venue id spaces when several executors run in
    // one process (TwoLeg): venue A base 1'000'000, venue B 2'000'000, ...
    // R-04: AUTH token-only authentication (HMAC rejected - local EA can read secrets).
    EaOrderVenue(std::uint16_t port, std::string symbol_note = "",
                 std::uint64_t id_base = 1, std::string auth_token = "");
    ~EaOrderVenue() override;

    EaOrderVenue(const EaOrderVenue&)            = delete;
    EaOrderVenue& operator=(const EaOrderVenue&) = delete;

    std::uint64_t send_order(const OrderRequest& req) override;
    std::optional<ExecutionReport> poll_report() override;

    // Crash recovery: ask the EA for a full position-ticket snapshot. The
    // request is remembered while disconnected and re-sent after the next
    // EA attach; poll_report() parses POS/AUDITEND lines into snapshots_.
    void request_audit(const char* symbol) override;
    bool take_audit(TerminalSnapshot& out) override;
    // S12: ask the EA for min/max/step, digits/point, fill modes and stops/
    // freeze levels. Remembered while disconnected and re-sent on attach.
    void request_symbol_spec(const char* symbol) override;
    bool take_symbol_spec(SymbolSpec& out) override;
    bool query_symbol_spec(const char* symbol, SymbolSpec& out) const override;
    bool cancel_order(std::uint64_t id) override;
    bool protect_position(std::uint32_t venue_id, std::uint64_t ticket,
                          Px sl_px, Px tp_px) override;
    // S8 outcome of the last protect_position() calls, in arrival order. The
    // engine logs a rejection and keeps the internal exit authoritative.
    bool take_protect_result(ProtectResult& out) override;

    // Market Watch symbol list. request_symbol_list() remembers the request
    // while disconnected and re-sends it on the next attach; the reply stays
    // queued until the engine drains it with take_symbol_list().
    void request_symbol_list() override;
    bool take_symbol_list(EaSymbolList& out) override;

    bool ea_connected() const noexcept { return client_fd_ >= 0; }
    std::uint64_t dropped_orders() const noexcept { return dropped_; }

    // R-14: cap REPORT lines returned to the hot path per wall-clock second.
    // Excess reports stay queued (never dropped); 0 disables the cap.
    void set_report_rate_limit(int per_sec) noexcept {
        report_budget_per_sec_ = per_sec > 0 ? per_sec : 0;
    }
    std::uint64_t rate_limited_polls() const noexcept {
        return rate_limited_polls_;
    }

    // Crash recovery metadata: this listener's executor venue and the
    // wire-symbol aliases its EA actually trades. The engine asks AUDIT with
    // the canonical symbol and normalizes POS/AUDITEND back to it.
    void set_recovery_venue(std::uint32_t venue_id) noexcept {
        venue_id_ = venue_id;
    }
    // Also applied to SPEC| and to the symbol field of ORDER|: a broker
    // terminal may know the instrument by a different native name than the
    // config. AUDIT/SPEC answers are normalized back to canonical.
    void set_audit_alias(std::string canonical, std::string wire) {
        if (canonical.empty() || wire.empty() || canonical == wire) return;
        canonical_to_wire_[canonical] = std::move(wire);
        wire_to_canonical_[canonical_to_wire_[canonical]] = canonical;
    }

private:
    void accept_client();
    void send_line(const std::string& line);
    void flush_spec_requests();
    std::string audit_wire_symbol(const std::string& canonical) const;
    std::string audit_canonical_symbol(const std::string& wire) const;

    std::uint16_t port_;
    std::string   symbol_note_;
    std::intptr_t listen_fd_ = -1;
    std::intptr_t client_fd_ = -1;
    std::string   acc_;
    std::string   auth_token_;
    bool          authed_ = false;
    bool          auth_warned_ = false;
    std::deque<ExecutionReport> reports_;
    std::map<std::string, TerminalSnapshot> snapshots_; // symbol -> snapshot
    std::map<std::string, TerminalSnapshot> partial_;   // building snapshots
    std::map<std::string, bool>             want_;       // pending AUDIT requests
    // S12: canonical symbol -> latest broker spec / request pending, plus
    // parsed SPEC events awaiting the engine's take_symbol_spec().
    std::map<std::string, SymbolSpec>      broker_specs_;
    std::map<std::string, bool>             want_spec_;
    std::deque<SymbolSpec>                  spec_events_;
    std::deque<ProtectResult>               protect_events_;
    // Market Watch list: one request pending flag (offline-safe) plus the
    // partially accumulated reply until SYMBOLEND seals it.
    bool                                    want_symbol_list_ = false;
    bool                                    have_symbol_list_ = false;
    EaSymbolList                            symbol_list_;
    EaSymbolList                            symbol_partial_;
    std::map<std::string, std::string>      canonical_to_wire_;
    std::map<std::string, std::string>      wire_to_canonical_;
    std::uint32_t   venue_id_ = 0;
    bool            need_flush_ = false;                 // flush on EA attach
    std::uint64_t next_id_  = 1;   // starts at id_base
    std::uint64_t dropped_  = 0;
    // Phase 0 Execution Control: order send -> EA REPORT latency, keyed by
    // engine order id; erased on terminal FILLED/REJECTED.
    std::map<std::uint64_t, Nanos> sent_ns_;
    int           report_budget_per_sec_ = 200;
    int           report_budget_ = 0;
    Nanos         report_budget_ns_ = 0;
    std::uint64_t   rate_limited_polls_ = 0;
};

} // namespace hft