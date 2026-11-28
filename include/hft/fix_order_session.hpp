#pragma once
// FIX 4.4 order-entry venue: Logon (35=A) + NewOrderSingle (35=D, Market 40=1,
// FOK 59=4) + ExecutionReport (35=8) parsing, built on FixCodec.
//
// FIX 4.4 facts (standard tags):
//   35=A  Logon: 98=0, 108=heartbeat, 141=Y reset seqnums
//   35=D  NewOrderSingle: 11 ClOrdID, 21 HandlInst=1, 55 Symbol,
//         54 Side (1=Buy, 2=Sell), 38 OrderQty, 40 OrdType=1 (Market),
//         59 TimeInForce=4 (Fill or Kill)
//   35=8  ExecutionReport: 37 OrderID, 11 ClOrdID, 17 ExecID,
//         150 ExecType (0=New, 4=Canceled, 8=Rejected, F=Trade),
//         39 OrdStatus, 14 CumQty, 6 AvgPx, 151 LeavesQty, 58 Text
//   35=0  Heartbeat, 35=1 TestRequest (echo tag 112), 35=5 Logout
// Transport: plain TCP, or implicit TLS (cfg.ssl) via TlsSocket; FIX 4.4
// payloads are identical either way. Needs a TLS order venue configured.
#include "execution.hpp"
#include "fix_session.hpp" // FixCodec
#include "fix_log.hpp"

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace hft {

class TlsSocket; // S24

struct FixOrderVenueConfig {
    std::string   host;
    std::uint16_t port          = 0;
    std::string   begin_string  = "FIX.4.4";
    std::string   sender_comp_id;
    std::string   sender_sub_id  = "ORDER";
    std::string   target_comp_id;
    std::string   target_sub_id;
    std::string   username;      // 553
    std::string   password;      // 554 — env FIXORDER_PASSWORD, never config
    // S24: optional TLS transport + per-session FIX logs (554/925 redacted).
    bool          ssl            = false;
    std::string   tls_version    = "TLS12"; // TLS12/TLS11/TLS/SSL3
    std::string   log_prefix;
    std::string   symbol;        // single-symbol value on NewOrderSingle
    int           heart_bt_int   = 30;
    // Multi-symbol: (TickData.symbol name, wire symbol on 55=)
    std::vector<std::pair<std::string, std::string>> symbols;
    // cTrader FIX API (cFixApi) conventions:
    bool volume_in_units     = false; // 38= units (1 lot = 100000) vs lots ("0.01")
    bool omit_time_in_force  = false; // 59 deprecated on cFIX (auto from 40)
    bool omit_handl_inst     = false; // 21 rejected by cFIX ("Invalid tag number")
};

// Free helpers (unit-testable): NewOrderSingle field list and the 35=8
// ExecutionReport parser. Used by FixOrderSession internally.
std::string fix_timestamp_utc();
std::vector<std::string> build_new_order_single(std::uint64_t cl_ord_id,
                                                const std::string& symbol,
                                                Side side, Lots qty_micro,
                                                std::uint64_t position_id = 0,
                                                bool volume_in_units = false,
                                                bool omit_time_in_force = false,
                                                bool omit_handl_inst = false);
bool parse_execution_report_44(const std::string& frame, ExecutionReport& out,
                               bool volume_in_units = false);

// Runs on the trading thread (the order path is not the < 5 us hot path in
// the MVP; the plan's co-location latency targets come later with a
// dedicated order thread + kernel-bypass sockets).
class FixOrderSession final : public IOrderVenue {
public:
    explicit FixOrderSession(FixOrderVenueConfig cfg);
    ~FixOrderSession() override;
    FixOrderSession(const FixOrderSession&)            = delete;
    FixOrderSession& operator=(const FixOrderSession&) = delete;

    std::uint64_t send_order(const OrderRequest& req) override;
    std::optional<ExecutionReport> poll_report() override;

    bool connected() const noexcept { return state_ == State::LoggedOn; }
    std::uint64_t gaps() const noexcept { return gaps_; }
    std::uint64_t dupes() const noexcept { return dupes_; }

private:
    enum class State { Disconnected, LogonSent, LoggedOn };

    bool ensure_connected();
    void connect_and_logon();
    void send_frame(std::vector<std::string> fields);
    void handle_frame(const std::string& frame);
    void drain_socket();
    void close_socket(Nanos retry_delay_ns = 0);
    std::vector<std::string> header(const char* msg_type);
    static std::string fix_timestamp();

    FixOrderVenueConfig         cfg_;
    std::intptr_t               sock_ = -1;
    std::unique_ptr<TlsSocket>  tls_;  // S24: non-null when cfg_.ssl
    FixLog                      log_;  // S24: message + event logs
    bool transport_up() const noexcept; // underlying socket/TLS is usable
    State                       state_ = State::Disconnected;
    std::int64_t                out_seq_ = 1;
    std::uint64_t               next_clordid_ = 1;
    std::uint64_t               frames_rx_ = 0;
    std::uint64_t               gaps_ = 0;
    std::uint64_t               dupes_ = 0;
    FixCodec                    codec_;
    FixSeqTracker               in_seq_;
    std::deque<ExecutionReport> reports_;
    // Phase 0 Execution Control: send -> first/last report latency. Keyed by
    // engine ClOrdID; erased on terminal FILLED/REJECTED.
    std::map<std::uint64_t, Nanos> sent_ns_;
    Nanos                       last_rx_ns_ = 0;
    Nanos                       last_tx_ns_ = 0;
    Nanos                       next_retry_ns_ = 0;
};

} // namespace hft
