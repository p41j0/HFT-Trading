#include "hft/market_data.hpp"

#include <algorithm>
#include <cstring>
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
#ifdef HFT_ENABLE_DPDK
#include <rte_eal.h>
#include <rte_ethdev.h>
#include <rte_mbuf.h>
#endif
#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <utility>
#include <vector>
#endif

namespace hft {
namespace {

#ifdef _WIN32
// One shared WSA init for all sockets in the process.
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

} // namespace

// --- ReplaySource -----------------------------------------------------------

ReplaySource::ReplaySource(std::string path, std::uint32_t venue_id,
                           std::size_t lines_per_poll)
    : path_(std::move(path)),
      venue_id_(venue_id),
      lines_per_poll_(lines_per_poll ? lines_per_poll : 1),
      in_(path_) {}

std::size_t ReplaySource::poll(TickBuffer& sink) {
    if (done_ || !in_.is_open()) {
        done_ = true;
        return 0;
    }

    std::size_t pushed = 0;
    while (pushed < lines_per_poll_ && std::getline(in_, line_)) {
        if (line_.empty() || line_[0] == '#') continue;
        // Replay files use '|' as the field separator; FIX on the wire uses SOH.
        std::replace(line_.begin(), line_.end(), '|', '\x01');
        const auto r = parser_.parse(line_.data(), line_.size(), venue_id_);
        if (r.ok) {
            sink.push(r.tick);
            ++pushed;
        }
    }
    if (!in_.good()) done_ = true; // eof/fail -> stream exhausted
    return pushed;
}

// --- SymbolRemapSource ------------------------------------------------------

SymbolRemapSource::SymbolRemapSource(
    std::unique_ptr<IMarketDataSource> inner,
    std::vector<std::pair<std::string, std::string>> map)
    : inner_(std::move(inner)), map_(std::move(map)), stash_(256) {}

std::size_t SymbolRemapSource::poll(TickBuffer& sink) {
    const std::size_t n = inner_->poll(stash_);
    std::size_t pushed = 0;
    TickData t{};
    while (stash_.pop(t)) {
        for (const auto& [from, to] : map_) {
            if (std::strcmp(t.symbol, from.c_str()) == 0) {
                std::strncpy(t.symbol, to.c_str(), sizeof(t.symbol) - 1);
                t.symbol[sizeof(t.symbol) - 1] = '\0';
                break;
            }
        }
        if (sink.push(t)) ++pushed;
    }
    return pushed;
}

// --- UdpSource --------------------------------------------------------------

UdpSource::UdpSource(std::uint16_t port, std::uint32_t venue_id,
                     std::string group)
    : port_(port), venue_id_(venue_id) {
#ifdef _WIN32
    wsa();
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return;
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    fd_ = static_cast<std::intptr_t>(s);
#else
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return;
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
    fd_ = static_cast<std::intptr_t>(s);
#endif

    sockaddr_in addr{};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port        = htons(port_);

#ifdef _WIN32
    if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        closesocket(s);
        fd_ = -1;
    }
#else
    if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(s);
        fd_ = -1;
    }
#endif
    if (fd_ >= 0 && !group.empty()) {
        ip_mreq mreq{};
        mreq.imr_multiaddr.s_addr = inet_addr(group.c_str());
        mreq.imr_interface.s_addr = htonl(INADDR_ANY);
#ifdef _WIN32
        joined_ = setsockopt(static_cast<SOCKET>(fd_), IPPROTO_IP,
                             IP_ADD_MEMBERSHIP,
                             reinterpret_cast<const char*>(&mreq),
                             sizeof(mreq)) == 0;
#else
        joined_ = setsockopt(static_cast<int>(fd_), IPPROTO_IP,
                             IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) == 0;
#endif
    }
}

UdpSource::~UdpSource() {
#ifdef _WIN32
    if (fd_ >= 0) closesocket(static_cast<SOCKET>(fd_));
#else
    if (fd_ >= 0) ::close(static_cast<int>(fd_));
#endif
}

std::size_t UdpSource::poll(TickBuffer& sink) {
    if (fd_ < 0) return 0;

    constexpr int kMaxDatagramsPerPoll = 64;
    char          buf[2048];
    std::size_t   pushed = 0;
    for (int i = 0; i < kMaxDatagramsPerPoll; ++i) {
#ifdef _WIN32
        const int n = recvfrom(static_cast<SOCKET>(fd_), buf, sizeof(buf), 0, nullptr, nullptr);
#else
        const auto n = recvfrom(static_cast<int>(fd_), buf, sizeof(buf), MSG_DONTWAIT,
                                nullptr, nullptr);
#endif
        if (n <= 0) break; // empty / would-block
        const auto r = parser_.parse(buf, static_cast<std::size_t>(n), venue_id_);
        if (r.ok && sink.push(r.tick)) ++pushed;
    }
    return pushed;
}

// --- TcpSource --------------------------------------------------------------
// Line-oriented TCP listener for price feeders that cannot use UDP —
// e.g. the MQL5 EA connector (MQL5 sockets are TCP-only). One client at a
// time; one FIX-style frame per line, '|' separators, '\n' terminator.

TcpSource::TcpSource(std::uint16_t port, std::uint32_t venue_id)
    : port_(port), venue_id_(venue_id) {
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
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port        = htons(port_);

#ifdef _WIN32
    if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR ||
        listen(s, 1) == SOCKET_ERROR) {
        closesocket(s);
        listen_fd_ = -1;
    }
#else
    if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0 || listen(s, 1) < 0) {
        ::close(s);
        listen_fd_ = -1;
    }
#endif
}

TcpSource::~TcpSource() {
#ifdef _WIN32
    if (client_fd_ >= 0) closesocket(static_cast<SOCKET>(client_fd_));
    if (listen_fd_ >= 0) closesocket(static_cast<SOCKET>(listen_fd_));
#else
    if (client_fd_ >= 0) ::close(static_cast<int>(client_fd_));
    if (listen_fd_ >= 0) ::close(static_cast<int>(listen_fd_));
#endif
}

std::size_t TcpSource::poll(TickBuffer& sink) {
    if (listen_fd_ < 0) return 0;
    std::size_t pushed = 0;

    // Accept a single feeder client when none is attached; a SECOND client
    // (misconfigured terminal pointing at the wrong venue port) is closed
    // immediately so it fails loudly instead of sitting as a zombie.
    if (client_fd_ < 0) {
#ifdef _WIN32
        SOCKET c = accept(static_cast<SOCKET>(listen_fd_), nullptr, nullptr);
        if (c != INVALID_SOCKET) {
            client_fd_ = static_cast<std::intptr_t>(c);
            std::printf("tcp source :%u: feeder connected\n",
                        static_cast<unsigned>(port_));
        }
#else
        const int c = static_cast<int>(accept(static_cast<int>(listen_fd_), nullptr, nullptr));
        if (c >= 0) {
            client_fd_ = static_cast<std::intptr_t>(c);
            std::printf("tcp source :%u: feeder connected\n",
                        static_cast<unsigned>(port_));
        }
#endif
    } else {
        // slot taken: reject any queued second connection right away
#ifdef _WIN32
        SOCKET extra = accept(static_cast<SOCKET>(listen_fd_), nullptr, nullptr);
        if (extra != INVALID_SOCKET) {
            std::printf("tcp source :%u: SECOND feeder rejected (port already served)\n",
                        static_cast<unsigned>(port_));
            closesocket(extra);
        }
#else
        const int extra = static_cast<int>(accept(static_cast<int>(listen_fd_), nullptr, nullptr));
        if (extra >= 0) {
            std::printf("tcp source :%u: SECOND feeder rejected (port already served)\n",
                        static_cast<unsigned>(port_));
            ::close(extra);
        }
#endif
    }
    if (client_fd_ < 0) return 0;

    char buf[2048];
#ifdef _WIN32
    const int n = recv(static_cast<SOCKET>(client_fd_), buf, sizeof(buf), 0);
#else
    const auto n = recv(static_cast<int>(client_fd_), buf, sizeof(buf), 0);
#endif
    if (n == 0) { // feeder closed the connection (FIN)
        std::printf("tcp source :%u: feeder disconnected\n",
                    static_cast<unsigned>(port_));
#ifdef _WIN32
        closesocket(static_cast<SOCKET>(client_fd_));
#else
        ::close(static_cast<int>(client_fd_));
#endif
        client_fd_ = -1;
        acc_.clear();
        return 0;
    }
    if (n < 0) {
        // not merely would-block: a reset/aborted peer (client crash, force
        // kill) must free the slot or the source goes deaf forever
#ifdef _WIN32
        const int err = WSAGetLastError();
        if (err != WSAEWOULDBLOCK && err != WSAEINPROGRESS) {
            std::printf("tcp source :%u: feeder connection lost (err %d)\n",
                        static_cast<unsigned>(port_), err);
            closesocket(static_cast<SOCKET>(client_fd_));
            client_fd_ = -1;
            acc_.clear();
        }
#else
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            std::printf("tcp source :%u: feeder connection lost (err %d)\n",
                        static_cast<unsigned>(port_), errno);
            ::close(static_cast<int>(client_fd_));
            client_fd_ = -1;
            acc_.clear();
        }
#endif
        return pushed;
    }

    acc_.append(buf, static_cast<std::size_t>(n));
    std::size_t start = 0;
    while (true) {
        const std::size_t nl = acc_.find('\n', start);
        if (nl == std::string::npos) break;
        std::string line = acc_.substr(start, nl - start);
        start = nl + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        std::replace(line.begin(), line.end(), '|', '\x01');
        const auto r = parser_.parse(line.data(), line.size(), venue_id_);
        if (r.ok && sink.push(r.tick)) ++pushed;
    }
    acc_.erase(0, start);
    if (acc_.size() > 65536) acc_.clear(); // runaway partial frame — drop
    return pushed;
}

std::vector<std::string> split_eal_args(const std::string& args) {
    std::vector<std::string> out;
    std::istringstream iss(args);
    std::string tok;
    while (iss >> tok) out.push_back(std::move(tok));
    return out;
}

// --- DpdkSource --------------------------------------------------------------
// Linux DPDK packet source (zero-copy, <10μs target latency). The stub build
// (Windows, or Linux without -DHFT_ENABLE_DPDK=ON) never initializes and
// returns 0 ticks, so the pipeline falls back to the UDP/TCP feeds unchanged.
// The fast path: rte_eth_rx_burst -> strip Ethernet/IPv4/UDP headers ->
// FixMarketDataParser::parse -> TickBuffer. One EAL per process, owned by the
// first DpdkSource instance; mbuf pools are per-port. One instance per port.
#if defined(_WIN32) || !defined(HFT_ENABLE_DPDK)

DpdkSource::DpdkSource(int port, std::uint32_t venue_id, std::string eal_args)
    : port_(port), venue_id_(venue_id), eal_args_(std::move(eal_args)) {}

DpdkSource::~DpdkSource() = default;

std::size_t DpdkSource::poll(TickBuffer&) {
    return 0; // no DPDK backend on this build — feed stays empty
}

#else // Linux + HFT_ENABLE_DPDK: real DPDK fast path

namespace {

constexpr std::uint16_t kDpdkBurst     = 32;
constexpr std::uint16_t kDpdkNbRxd     = 1024;
constexpr std::uint32_t kDpdkMbufCount = 4096;
// 4096-byte data room: fits standard 1500B MTU with room to spare, covers
// jumbo frames, and satisfies PMDs whose rx_queue_setup reserves extra
// per-frame space (af_packet wanted 2016B usable — 2048 did not fit).
constexpr std::uint16_t kDpdkDataRoom  = 4096;

// Wire headers (network byte order) — self-contained so the packet walk needs
// nothing beyond rte_pktmbuf_mtod. VLAN-tagged frames (0x8100) are skipped.
struct __attribute__((packed)) EthHdr {
    std::uint8_t  dst[6];
    std::uint8_t  src[6];
    std::uint16_t ether_type;
};
static_assert(sizeof(EthHdr) == 14, "");

struct __attribute__((packed)) Ipv4Hdr {
    std::uint8_t  ver_ihl; // high nibble = version 4, low = IHL in 32-bit words
    std::uint8_t  tos;
    std::uint16_t total_len;
    std::uint16_t id;
    std::uint16_t flags_frag;
    std::uint8_t  ttl;
    std::uint8_t  proto; // 17 = UDP
    std::uint16_t checksum;
    std::uint32_t src_ip;
    std::uint32_t dst_ip;
};
static_assert(sizeof(Ipv4Hdr) == 20, "");

struct __attribute__((packed)) UdpHdr {
    std::uint16_t src_port;
    std::uint16_t dst_port;
    std::uint16_t length; // header + payload, network order
    std::uint16_t checksum;
};
static_assert(sizeof(UdpHdr) == 8, "");

// Locate the UDP payload of an Ethernet/IPv4/UDP frame. Non-UDP (or clipped)
// frames yield nullptr; the payload is clamped to what the NIC delivered.
const char* udp_payload(const char* data, std::size_t len, std::size_t* out_len) {
    *out_len = 0;
    if (len < sizeof(EthHdr) + sizeof(Ipv4Hdr) + sizeof(UdpHdr)) return nullptr;
    const auto* eth = reinterpret_cast<const EthHdr*>(data);
    if (eth->ether_type != htons(0x0800)) return nullptr; // IPv4 only
    const auto* ip = reinterpret_cast<const Ipv4Hdr*>(data + sizeof(EthHdr));
    if ((ip->ver_ihl >> 4) != 4 || ip->proto != 17) return nullptr;
    const std::size_t ihl = static_cast<std::size_t>(ip->ver_ihl & 0x0F) * 4;
    if (ihl < sizeof(Ipv4Hdr)) return nullptr; // no IPv4 options support
    if (len < sizeof(EthHdr) + ihl + sizeof(UdpHdr)) return nullptr;
    const auto* udp =
        reinterpret_cast<const UdpHdr*>(data + sizeof(EthHdr) + ihl);
    const std::size_t udp_len = ntohs(udp->length);
    if (udp_len < sizeof(UdpHdr)) return nullptr;
    const std::size_t avail = len - sizeof(EthHdr) - ihl - sizeof(UdpHdr);
    std::size_t plen = udp_len - sizeof(UdpHdr);
    if (plen > avail) plen = avail;
    *out_len = plen;
    return plen ? data + sizeof(EthHdr) + ihl + sizeof(UdpHdr) : nullptr;
}

} // namespace

DpdkSource::DpdkSource(int port, std::uint32_t venue_id, std::string eal_args)
    : port_(port), venue_id_(venue_id), eal_args_(std::move(eal_args)) {
    // EAL: one per process, owned by the first DpdkSource. Minimal defaults —
    // single lcore (rte_eth_rx_burst runs on the calling feed thread) and
    // 4 memory channels. Host-specific extras (vdevs e.g. af_packet,
    // PCI allow-list, --no-huge in VMs) come from HFT_DPDK_EAL_ARGS,
    // space-separated. Storage is static: EAL keeps the argv pointers for
    // the process lifetime.
    static const bool eal_ok = [] {
        static std::vector<std::string> store;
        static std::vector<char*>       argv;
        store.emplace_back("hft");
        for (const char* a : {"-l", "0", "-n", "4"}) store.emplace_back(a);
        std::string extra = eal_args_;
        if (extra.empty()) {
            if (const char* env = std::getenv("HFT_DPDK_EAL_ARGS")) extra = env;
        }
        for (auto& tok : split_eal_args(extra))
            store.emplace_back(std::move(tok));
        argv.reserve(store.size());
        for (auto& s : store) argv.push_back(s.data());
        return rte_eal_init(static_cast<int>(argv.size()), argv.data()) >= 0;
    }();
    if (!eal_ok) return;

    const auto port_id = static_cast<std::uint16_t>(port_);
    if (!rte_eth_dev_is_valid_port(port_id)) return;

    rte_eth_conf dev_conf{};
    if (rte_eth_dev_configure(port_id, 1, 0 /*rx-only*/, &dev_conf) < 0) return;

    char pool_name[32];
    std::snprintf(pool_name, sizeof(pool_name), "hft_rx_%u", port_id);
    auto* pool = rte_pktmbuf_pool_create(pool_name, kDpdkMbufCount,
                                         250 /*cache*/, 0, kDpdkDataRoom,
                                         SOCKET_ID_ANY);
    if (pool == nullptr) return;

    if (rte_eth_rx_queue_setup(port_id, 0, kDpdkNbRxd, SOCKET_ID_ANY,
                               nullptr, pool) < 0) {
        rte_mempool_free(pool);
        return;
    }
    if (rte_eth_dev_start(port_id) < 0) {
        rte_mempool_free(pool);
        return;
    }

    port_id_     = port_id;
    mbuf_pool_   = pool;
    initialized_ = true;

    // bare-metal preflight visibility: NUMA socket + lcore count + hugepage
    // mode (the EAL args decide); mismatch with the NIC socket is the classic
    // silent throughput cliff.
    const unsigned lcores = rte_lcore_count();
    const int      socket = rte_socket_id();
    const bool     no_huge = eal_args_.find("--no-huge") != std::string::npos;
    std::printf("dpdk: port %d ready lcores=%u socket=%d hugepages=%s\n",
                port_, lcores, socket, no_huge ? "no" : "yes");
    if (lcores < 2)
        std::printf("dpdk: WARN single lcore - feed thread shares the main core\n");
}

DpdkSource::~DpdkSource() {
    if (!initialized_) return;
    const auto port_id = static_cast<std::uint16_t>(port_id_);
    rte_eth_dev_stop(port_id);
    rte_eth_dev_close(port_id);
    rte_mempool_free(static_cast<rte_mempool*>(mbuf_pool_));
}

std::size_t DpdkSource::poll(TickBuffer& sink) {
    if (!initialized_) return 0;

    rte_mbuf* bufs[kDpdkBurst];
    const std::uint16_t nb_rx = rte_eth_rx_burst(
        static_cast<std::uint16_t>(port_id_), 0, bufs, kDpdkBurst);

    std::size_t pushed = 0;
    for (std::uint16_t i = 0; i < nb_rx; ++i) {
        rte_mbuf*       m    = bufs[i];
        const char*     data = rte_pktmbuf_mtod(m, const char*);
        const std::size_t len = rte_pktmbuf_pkt_len(m);

        std::size_t payload_len = 0;
        const char* payload     = udp_payload(data, len, &payload_len);
        if (payload != nullptr) {
            const auto r = parser_.parse(payload, payload_len, venue_id_);
            if (r.ok && sink.push(r.tick)) ++pushed;
        }
        rte_pktmbuf_free(m); // always recycle — a bad frame never leaks an mbuf
    }
    return pushed;
}

#endif // _WIN32 || !HFT_ENABLE_DPDK

} // namespace hft
