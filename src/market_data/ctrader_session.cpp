#include "hft/ctrader_session.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace hft {

// --- ProtoCodec ---------------------------------------------------------------

void ProtoCodec::put_varint(std::string& out, std::uint64_t v) {
    while (v >= 0x80) {
        out.push_back(static_cast<char>((v & 0x7F) | 0x80));
        v >>= 7;
    }
    out.push_back(static_cast<char>(v));
}

bool ProtoCodec::get_varint(const char* d, std::size_t n, std::size_t& pos,
                            std::uint64_t& v) {
    v         = 0;
    int shift = 0;
    while (pos < n) {
        const std::uint8_t b = static_cast<std::uint8_t>(d[pos++]);
        v |= static_cast<std::uint64_t>(b & 0x7F) << shift;
        if ((b & 0x80) == 0) return true;
        shift += 7;
        if (shift >= 64) return false; // malformed
    }
    return false; // truncated
}

std::string ProtoCodec::tag(std::uint32_t field, std::uint32_t wire_type) {
    std::string t;
    put_varint(t, (static_cast<std::uint64_t>(field) << 3) | wire_type);
    return t;
}

void ProtoCodec::put_i64(std::string& m, std::uint32_t field, std::int64_t v) {
    m += tag(field, 0);
    put_varint(m, static_cast<std::uint64_t>(v));
}

void ProtoCodec::put_str(std::string& m, std::uint32_t field, const std::string& v) {
    m += tag(field, 2);
    put_varint(m, v.size());
    m += v;
}

void ProtoCodec::put_bytes(std::string& m, std::uint32_t field, const std::string& v) {
    put_str(m, field, v);
}

void ProtoCodec::put_double(std::string& m, std::uint32_t field, double v) {
    m += tag(field, 1); // wire type 1: 64-bit
    std::uint64_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    for (int i = 0; i < 8; ++i)
        m.push_back(static_cast<char>((bits >> (8 * i)) & 0xFF));
}

// --- message helpers ------------------------------------------------------------

std::string proto_wrap(std::uint32_t payload_type, const std::string& payload,
                       const std::string& client_msg_id) {
    std::string m;
    ProtoCodec::put_i64(m, 1, static_cast<std::int64_t>(payload_type));
    if (!payload.empty()) ProtoCodec::put_bytes(m, 2, payload);
    if (!client_msg_id.empty()) ProtoCodec::put_str(m, 3, client_msg_id);
    return m;
}

bool proto_unwrap(const char* d, std::size_t n, ProtoUnwrapped& out) {
    out.payload.clear();
    out.payload_type = 0;
    std::size_t pos = 0;
    while (pos < n) {
        std::uint64_t key = 0;
        if (!ProtoCodec::get_varint(d, n, pos, key)) return false;
        const std::uint32_t field = static_cast<std::uint32_t>(key >> 3);
        const std::uint32_t wt    = static_cast<std::uint32_t>(key & 7);

        if (wt == 0) { // varint
            std::uint64_t v = 0;
            if (!ProtoCodec::get_varint(d, n, pos, v)) return false;
            if (field == 1) out.payload_type = static_cast<std::uint32_t>(v);
        } else if (wt == 2) { // length-delimited
            std::uint64_t len = 0;
            if (!ProtoCodec::get_varint(d, n, pos, len)) return false;
            if (pos + len > n) return false;
            if (field == 2)
                out.payload.assign(d + pos, static_cast<std::size_t>(len));
            pos += static_cast<std::size_t>(len);
        } else {
            return false; // unsupported wire type inside ProtoMessage
        }
    }
    return true;
}

void proto_frame(std::string& out, const std::string& msg) {
    const std::uint32_t len = static_cast<std::uint32_t>(msg.size());
    const char pre[4] = {static_cast<char>(len & 0xFF),
                         static_cast<char>((len >> 8) & 0xFF),
                         static_cast<char>((len >> 16) & 0xFF),
                         static_cast<char>((len >> 24) & 0xFF)};
    out.append(pre, 4);
    out += msg;
}

bool parse_spot_event(const char* d, std::size_t n, ProtoSpot& out) {
    // ProtoOASpotEvent: accountId=2, symbolId=3, bid=4, ask=5, timestamp=8.
    std::size_t pos = 0;
    while (pos < n) {
        std::uint64_t key = 0;
        if (!ProtoCodec::get_varint(d, n, pos, key)) return false;
        const std::uint32_t field = static_cast<std::uint32_t>(key >> 3);
        const std::uint32_t wt    = static_cast<std::uint32_t>(key & 7);

        if (wt == 0) {
            std::uint64_t v = 0;
            if (!ProtoCodec::get_varint(d, n, pos, v)) return false;
            switch (field) {
                case 2: out.account_id = static_cast<std::int64_t>(v); break;
                case 3: out.symbol_id  = static_cast<std::int64_t>(v); break;
                case 4: out.bid = v; out.has_bid = true; break;
                case 5: out.ask = v; out.has_ask = true; break;
                case 8: out.timestamp = static_cast<std::int64_t>(v); break;
                default: break;
            }
        } else if (wt == 2) {
            std::uint64_t len = 0;
            if (!ProtoCodec::get_varint(d, n, pos, len)) return false;
            if (pos + len > n) return false;
            pos += static_cast<std::size_t>(len); // skip unknown field
        } else {
            return false;
        }
    }
    return true;
}

std::string build_new_order_req(std::int64_t account_id, std::int64_t symbol_id,
                                Side side, Lots qty_micro,
                                const std::string& client_order_id) {
    // ProtoOANewOrderReq (market): 2 accountId, 3 symbolId, 4 orderType
    // (MARKET=1), 5 tradeSide (BUY=1/SELL=2), 6 volume in 1/100 unit,
    // 18 clientOrderId. 1 micro-lot (0.01 lot) = 1000 units = 100,000 cents.
    const std::int64_t volume_cents = qty_micro * 100000; // EXACT
    std::string m;
    ProtoCodec::put_i64(m, 2, account_id);
    ProtoCodec::put_i64(m, 3, symbol_id);
    ProtoCodec::put_i64(m, 4, 1); // ORDER_TYPE_MARKET
    ProtoCodec::put_i64(m, 5, side == Side::Buy ? 1 : 2);
    ProtoCodec::put_i64(m, 6, volume_cents);
    if (!client_order_id.empty()) ProtoCodec::put_str(m, 18, client_order_id);
    return m;
}

namespace {
// Parse the embedded ProtoOAOrder (5) / ProtoOADeal (6) sub-messages.
// ProtoOAOrder: 1 orderId, 7 executionPrice (double), 8 executedVolume, 17 clientOrderId.
// ProtoOADeal: 3 positionId, 5 filledVolume (cents), 10 executionPrice (double).
struct EmbeddedFacts {
    std::int64_t  order_id        = 0;
    std::int64_t  position_id     = 0;
    std::uint64_t client_order_id = 0;
    double        price           = 0.0;
    std::int64_t  filled_cents    = 0;
    bool          has_price       = false;
    bool          has_filled      = false;
};

bool parse_embedded(const char* d, std::size_t n, EmbeddedFacts& f) {
    std::size_t pos = 0;
    while (pos < n) {
        std::uint64_t key = 0;
        if (!ProtoCodec::get_varint(d, n, pos, key)) return false;
        const std::uint32_t field = static_cast<std::uint32_t>(key >> 3);
        const std::uint32_t wt    = static_cast<std::uint32_t>(key & 7);

        if (wt == 0) {
            std::uint64_t v = 0;
            if (!ProtoCodec::get_varint(d, n, pos, v)) return false;
            switch (field) {
                case 1: f.order_id    = static_cast<std::int64_t>(v); break;
                case 3: f.position_id = static_cast<std::int64_t>(v); break;
                case 5: f.filled_cents = static_cast<std::int64_t>(v);
                        f.has_filled = true; break;
                case 8: f.filled_cents = static_cast<std::int64_t>(v);
                        f.has_filled = true; break;
                default: break;
            }
        } else if (wt == 1) { // fixed64 (double)
            if (pos + 8 > n) return false;
            std::uint64_t bits = 0;
            for (int i = 0; i < 8; ++i)
                bits |= static_cast<std::uint64_t>(
                            static_cast<std::uint8_t>(d[pos + i]))
                    << (8 * i);
            pos += 8;
            if (field == 7 || field == 10) {
                std::memcpy(&f.price, &bits, sizeof(f.price));
                f.has_price = true;
            }
        } else if (wt == 2) {
            std::uint64_t len = 0;
            if (!ProtoCodec::get_varint(d, n, pos, len)) return false;
            if (pos + len > n) return false;
            if (field == 17) { // clientOrderId (our numeric id)
                std::string s(d + pos, static_cast<std::size_t>(len));
                f.client_order_id = std::strtoull(s.c_str(), nullptr, 10);
            }
            pos += static_cast<std::size_t>(len);
        } else if (wt == 5) { // fixed32 — skip
            if (pos + 4 > n) return false;
            pos += 4;
        } else {
            return false;
        }
    }
    return true;
}
} // namespace

bool parse_execution_event(const char* d, std::size_t n, ProtoExecution& out) {
    // ProtoOAExecutionEvent: executionType=3, order=5, deal=6, errorCode=9.
    std::size_t pos = 0;
    while (pos < n) {
        std::uint64_t key = 0;
        if (!ProtoCodec::get_varint(d, n, pos, key)) return false;
        const std::uint32_t field = static_cast<std::uint32_t>(key >> 3);
        const std::uint32_t wt    = static_cast<std::uint32_t>(key & 7);

        if (wt == 0) {
            std::uint64_t v = 0;
            if (!ProtoCodec::get_varint(d, n, pos, v)) return false;
            if (field == 3) out.execution_type = static_cast<std::int64_t>(v);
        } else if (wt == 2) {
            std::uint64_t len = 0;
            if (!ProtoCodec::get_varint(d, n, pos, len)) return false;
            if (pos + len > n) return false;
            if (field == 5 || field == 6) {
                EmbeddedFacts f;
                if (parse_embedded(d + pos, static_cast<std::size_t>(len), f)) {
                    if (f.order_id) out.order_id = f.order_id;
                    if (f.position_id) out.position_id = f.position_id;
                    if (f.has_price) out.price = f.price;
                    if (f.has_filled && f.filled_cents > 0)
                        out.filled_micro =
                            static_cast<Lots>(f.filled_cents / 100000); // EXACT:
                        // 1 micro-lot = 0.01 lot = 1000 units = 100000 cents
                    if (f.client_order_id) out.client_order_id = f.client_order_id;
                }
            } else if (field == 9) {
                out.error_code.assign(d + pos, static_cast<std::size_t>(len));
            }
            pos += static_cast<std::size_t>(len);
        } else {
            return false;
        }
    }
    return true;
}

bool parse_error_res(const char* d, std::size_t n, std::string& error_code) {
    std::size_t pos = 0;
    while (pos < n) {
        std::uint64_t key = 0;
        if (!ProtoCodec::get_varint(d, n, pos, key)) return false;
        const std::uint32_t wt = static_cast<std::uint32_t>(key & 7);
        if (wt == 0) {
            std::uint64_t v = 0;
            if (!ProtoCodec::get_varint(d, n, pos, v)) return false;
        } else if (wt == 2) {
            std::uint64_t len = 0;
            if (!ProtoCodec::get_varint(d, n, pos, len)) return false;
            if (pos + len > n) return false;
            if ((key >> 3) == 1)
                error_code.assign(d + pos, static_cast<std::size_t>(len));
            pos += static_cast<std::size_t>(len);
        } else {
            return false;
        }
    }
    return true;
}

// --- CTraderSpotSession -----------------------------------------------------------

CTraderSpotSession::CTraderSpotSession(CTraderConfig cfg, std::uint32_t venue_id)
    : cfg_(std::move(cfg)), venue_id_(venue_id), tls_(new TlsSocket) {
    // multi-symbol maps (legacy single symbol as fallback)
    for (const auto& sn : cfg_.symbols) {
        name_by_id_[sn.first]  = sn.second;
        id_by_name_[sn.second] = sn.first;
    }
}

CTraderSpotSession::~CTraderSpotSession() { delete tls_; }

void CTraderSpotSession::drop_connection(Nanos retry_delay_ns) {
    tls_->close();
    state_         = State::Disconnected;
    rx_.clear();
    next_retry_ns_ = retry_delay_ns > 0 ? now_ns() + retry_delay_ns : 0;
}

void CTraderSpotSession::send_msg(std::uint32_t payload_type,
                                  const std::string& payload) {
    const std::string id = "hft" + std::to_string(++client_msg_seq_);
    std::string wire;
    proto_frame(wire, proto_wrap(payload_type, payload, id));
    if (!tls_->send_all(wire.data(), wire.size())) {
        drop_connection(5000000000LL);
        return;
    }
    last_tx_ns_ = now_ns();
}

void CTraderSpotSession::connect_and_start() {
    if (!tls_->connect(cfg_.host, cfg_.port)) {
        next_retry_ns_ = now_ns() + 5000000000LL;
        return;
    }
    rx_.clear();

    // Auth chain step 1: application credentials.
    std::string p;
    ProtoCodec::put_str(p, 1, cfg_.client_id);
    ProtoCodec::put_str(p, 2, cfg_.client_secret);
    send_msg(kProtoOAApplicationAuthReq, p);
    if (tls_->ok()) state_ = State::AppAuthSent;
}

void CTraderSpotSession::handle_payload(std::uint32_t type,
                                        const std::string& payload,
                                        TickBuffer& sink) {
    switch (type) {
        case kProtoOAApplicationAuthRes: {
            // Auth chain step 2: account credentials.
            std::string p;
            ProtoCodec::put_i64(p, 1, cfg_.account_id);
            ProtoCodec::put_str(p, 2, cfg_.access_token);
            send_msg(kProtoOAAccountAuthReq, p);
            if (tls_->ok()) state_ = State::AccAuthSent;
            break;
        }
        case kProtoOAAccountAuthRes: {
            // Auth chain step 3: subscribe to spot (Top of Book) for all
            // configured symbols (repeated symbolId field 2).
            std::string p;
            ProtoCodec::put_i64(p, 1, cfg_.account_id);
            if (!cfg_.symbols.empty()) {
                for (const auto& sn : cfg_.symbols)
                    ProtoCodec::put_i64(p, 2, sn.first);
            } else {
                ProtoCodec::put_i64(p, 2, cfg_.symbol_id);
            }
            send_msg(kProtoOASubscribeSpotsReq, p);
            if (tls_->ok()) state_ = State::Subscribed;
            break;
        }
        case kProtoOASubscribeSpotsRes:
            state_ = State::Subscribed; // confirmed by the server
            break;

        case kProtoOASpotEvent: {
            ProtoSpot sp;
            if (!parse_spot_event(payload.data(), payload.size(), sp)) break;
            ++events_rx_;
            if (!sp.has_bid || !sp.has_ask) break;
            // multi-symbol name lookup (skip unknown ids)
            std::string name;
            {
                const auto it = name_by_id_.find(sp.symbol_id);
                if (it == name_by_id_.end()) break;
                name = it->second;
            }
            if (cfg_.symbols.empty() && sp.symbol_id != cfg_.symbol_id) break;
            TickData t{};
            t.venue_id       = venue_id_;
            t.receive_ts_ns  = now_ns();
            t.exchange_ts_ns = sp.timestamp; // Unix ms (optional field)
            std::strncpy(t.symbol, name.c_str(), sizeof(t.symbol) - 1);
            // 1/100000 wire scale -> Px 1e-8: EXACT integer multiply
            t.bid = static_cast<Px>(sp.bid) * 1000;
            t.ask = static_cast<Px>(sp.ask) * 1000;
            sink.push(t);
            break;
        }

        case kProtoOAExecutionEvent: {
            ProtoExecution ex;
            if (!parse_execution_event(payload.data(), payload.size(), ex)) break;
            ExecutionReport rep{};
            rep.client_order_id = ex.client_order_id;
            rep.done_ns         = now_ns();
            switch (ex.execution_type) {
                case kExecOrderFilled:
                    std::snprintf(rep.status, sizeof(rep.status), "FILLED");
                    rep.filled_qty = ex.filled_micro;
                    rep.avg_price =
                        static_cast<Px>(std::llround(ex.price * 1e8));
                    break;
                case kExecOrderPartialFill:
                    std::snprintf(rep.status, sizeof(rep.status), "PARTIAL_FILL");
                    rep.filled_qty = ex.filled_micro; // incremental deal volume
                    rep.avg_price =
                        static_cast<Px>(std::llround(ex.price * 1e8));
                    break;
                case kExecOrderAccepted:
                    std::snprintf(rep.status, sizeof(rep.status), "ACCEPTED");
                    break;
                case kExecOrderRejected:
                    std::snprintf(rep.status, sizeof(rep.status), "REJECTED");
                    break;
                default:
                    std::snprintf(rep.status, sizeof(rep.status), "INFO");
                    break;
            }
            const std::lock_guard<std::mutex> lock(order_mtx_);
            report_queue_.push_back(rep);
            break;
        }

        case kProtoOAOrderErrorEvent: { // 2132: errorCode=2, description=7
            // Reuse parse_error_res (field 1 is errorCode here — remap first).
            std::string desc;
            std::string code;
            // walk fields: 2 errorCode, 7 description
            std::size_t pos = 0;
            while (pos < payload.size()) {
                std::uint64_t key = 0;
                if (!ProtoCodec::get_varint(payload.data(), payload.size(), pos, key))
                    break;
                const std::uint32_t wt = static_cast<std::uint32_t>(key & 7);
                if (wt == 0) {
                    if (!ProtoCodec::get_varint(payload.data(), payload.size(), pos, key))
                        break;
                } else if (wt == 2) {
                    std::uint64_t len = 0;
                    if (!ProtoCodec::get_varint(payload.data(), payload.size(), pos, len))
                        break;
                    if (pos + len > payload.size()) break;
                    if ((key >> 3) == 2)
                        code.assign(payload.data() + pos, static_cast<std::size_t>(len));
                    if ((key >> 3) == 7)
                        desc.assign(payload.data() + pos, static_cast<std::size_t>(len));
                    pos += static_cast<std::size_t>(len);
                } else {
                    break;
                }
            }
            std::printf("ctrader: order error %s (%s)\n", code.c_str(), desc.c_str());
            ExecutionReport rep{};
            std::snprintf(rep.status, sizeof(rep.status), "REJECTED");
            rep.done_ns = now_ns();
            const std::lock_guard<std::mutex> lock(order_mtx_);
            report_queue_.push_back(rep);
            break;
        }

        case kProtoErrorRes:
        case kProtoOAErrorRes: { // 50 or 2142 — bad creds / rejected request
            std::string code = "?";
            parse_error_res(payload.data(), payload.size(), code);
            std::printf("ctrader: server error %s — reconnecting\n", code.c_str());
            drop_connection(5000000000LL);
            break;
        }

        case kProtoHeartbeatEvent: // server keepalive -> answer with pong
            send_msg(kProtoPongRes, {});
            break;

        default: break; // unknown/unused payloads ignored
    }
}

void CTraderSpotSession::drain_order_queue() {
    std::deque<OrderRequest> orders;
    {
        const std::lock_guard<std::mutex> lock(order_mtx_);
        orders.swap(order_queue_);
    }
    while (!orders.empty()) {
        const OrderRequest req = orders.front();
        orders.pop_front();
        if (!tls_->ok() || state_ != State::Subscribed) {
            // not ready: reject locally so the caller is not left waiting
            ExecutionReport rep{};
            rep.client_order_id = req.client_order_id;
            std::snprintf(rep.status, sizeof(rep.status), "REJECTED");
            const std::lock_guard<std::mutex> lock(order_mtx_);
            report_queue_.push_back(rep);
            continue;
        }
        const std::string client_order_id = std::to_string(req.client_order_id);
        // resolve the wire symbolId for this order's symbol name
        std::int64_t sym_id = cfg_.symbol_id;
        {
            const auto it = id_by_name_.find(req.symbol);
            if (it != id_by_name_.end()) sym_id = it->second;
        }
        const std::string p = build_new_order_req(cfg_.account_id, sym_id,
                                                  req.side, req.qty,
                                                  client_order_id);
        send_msg(kProtoOANewOrderReq, p);
    }
}

std::size_t CTraderSpotSession::poll(TickBuffer& sink) {
    const std::uint64_t pushed0 = sink.pushed();

    if (!tls_->ok()) {
        if (now_ns() >= next_retry_ns_) connect_and_start();
        return static_cast<std::size_t>(sink.pushed() - pushed0);
    }

    // 1. submit queued market orders (feed thread owns the TLS socket)
    drain_order_queue();

    // 2. drain decrypted plaintext into the frame buffer
    char buf[8192];
    for (int i = 0; i < 16; ++i) {
        const int n = tls_->recv(buf, sizeof(buf));
        if (n <= 0) break;
        rx_.append(buf, static_cast<std::size_t>(n));
        if (!tls_->ok()) break;
    }

    // 3. extract length-prefixed messages
    while (rx_.size() >= 4) {
        const std::uint32_t len =
            static_cast<std::uint32_t>(static_cast<std::uint8_t>(rx_[0])) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(rx_[1])) << 8) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(rx_[2])) << 16) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(rx_[3])) << 24);
        if (len == 0 || len > (16u << 20)) { // 0 or > 16 MiB: resync
            rx_.clear();
            break;
        }
        if (rx_.size() < 4 + len) break; // incomplete message
        ProtoUnwrapped m;
        if (proto_unwrap(rx_.data() + 4, len, m))
            handle_payload(m.payload_type, m.payload, sink);
        rx_.erase(0, 4 + len);
        if (!tls_->ok()) break; // handle_payload may have dropped us
    }

    // 4. keepalive: ProtoPingReq every ping_interval_sec of silence
    if (state_ == State::Subscribed &&
        now_ns() - last_tx_ns_ >=
            static_cast<Nanos>(cfg_.ping_interval_sec) * 1000000000LL) {
        send_msg(kProtoPingReq, {});
    }

    return static_cast<std::size_t>(sink.pushed() - pushed0);
}

// --- IOrderVenue (trading thread) ---------------------------------------------------

std::uint64_t CTraderSpotSession::send_order(const OrderRequest& req) {
    OrderRequest copy = req;
    const std::uint64_t id =
        copy.client_order_id ? copy.client_order_id : next_client_order_id_++;
    copy.client_order_id = id;
    {
        const std::lock_guard<std::mutex> lock(order_mtx_);
        order_queue_.push_back(copy);
    }
    return id;
}

std::optional<ExecutionReport> CTraderSpotSession::poll_report() {
    const std::lock_guard<std::mutex> lock(order_mtx_);
    if (report_queue_.empty()) return std::nullopt;
    ExecutionReport rep = std::move(report_queue_.front());
    report_queue_.pop_front();
    return rep;
}

} // namespace hft
