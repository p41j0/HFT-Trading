#include "hft/market_data.hpp"

#include <algorithm>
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

// --- UdpSource --------------------------------------------------------------

UdpSource::UdpSource(std::uint16_t port, std::uint32_t venue_id)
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

    // Accept a single feeder client when none is attached.
    if (client_fd_ < 0) {
#ifdef _WIN32
        SOCKET c = accept(static_cast<SOCKET>(listen_fd_), nullptr, nullptr);
        if (c != INVALID_SOCKET) client_fd_ = static_cast<std::intptr_t>(c);
#else
        const int c = static_cast<int>(accept(static_cast<int>(listen_fd_), nullptr, nullptr));
        if (c >= 0) client_fd_ = static_cast<std::intptr_t>(c);
#endif
    }
    if (client_fd_ < 0) return 0;

    char buf[2048];
#ifdef _WIN32
    const int n = recv(static_cast<SOCKET>(client_fd_), buf, sizeof(buf), 0);
#else
    const auto n = recv(static_cast<int>(client_fd_), buf, sizeof(buf), 0);
#endif
    if (n == 0) { // feeder closed the connection
#ifdef _WIN32
        closesocket(static_cast<SOCKET>(client_fd_));
#else
        ::close(static_cast<int>(client_fd_));
#endif
        client_fd_ = -1;
        acc_.clear();
        return 0;
    }
    if (n < 0) return 0; // would-block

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

} // namespace hft
