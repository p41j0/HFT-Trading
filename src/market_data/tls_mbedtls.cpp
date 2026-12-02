// TlsSocket — mbedTLS backend (see tls_socket.hpp).
// Vendored third_party/mbedtls; CA bundle: third_party/ca-bundle.crt
// (override with env HFT_CA_BUNDLE). Works on Windows and Linux, replacing
// the SChannel backend that fails EncryptMessage under zig/mingw builds.
#include "hft/tls_socket.hpp"

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cstring>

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

#ifdef HFT_TLS_DEBUG
#define TLS_LOG(...) do { std::fprintf(stderr, __VA_ARGS__); } while (0)
#else
#define TLS_LOG(...)
#endif

// mbedTLS handshake polling: the socket is non-blocking, so the handshake
// callback waits briefly for readability while a handshake is in progress.
// Steady-state recv() never waits - an idle session must not stall the
// engine/feed thread (see FixOrderSession::poll_report).
thread_local bool tls_handshaking = false;
struct HandshakeFlag {
    HandshakeFlag() { tls_handshaking = true; }
    ~HandshakeFlag() { tls_handshaking = false; }
};

constexpr int          kHandshakeTimeoutMs = 5000;
constexpr const char*  kDefaultCaBundle    = "third_party/ca-bundle.crt";

int sock_send_cb(void* ctx, const unsigned char* buf, std::size_t len) {
    const auto fd = static_cast<std::intptr_t>(reinterpret_cast<std::size_t>(ctx));
#ifdef _WIN32
    const int n = ::send(static_cast<SOCKET>(static_cast<std::uintptr_t>(fd)),
                         reinterpret_cast<const char*>(buf),
                         static_cast<int>(len), 0);
    if (n >= 0) return n;
    const int err = WSAGetLastError();
    if (err == WSAEWOULDBLOCK || err == WSAEINPROGRESS)
        return MBEDTLS_ERR_SSL_WANT_WRITE;
#else
    const int n = static_cast<int>(
        ::send(static_cast<int>(fd), buf, len, MSG_NOSIGNAL));
    if (n >= 0) return n;
    const int err = errno;
    if (err == EAGAIN || err == EINPROGRESS)
        return MBEDTLS_ERR_SSL_WANT_WRITE;
#endif
    return MBEDTLS_ERR_NET_SEND_FAILED;
}

int sock_recv_cb(void* ctx, unsigned char* buf, std::size_t len) {
    const auto fd = static_cast<std::intptr_t>(reinterpret_cast<std::size_t>(ctx));
    if (tls_handshaking) {
        fd_set rset;
        FD_ZERO(&rset);
#ifdef _WIN32
        FD_SET(static_cast<SOCKET>(static_cast<std::uintptr_t>(fd)), &rset);
        timeval tv{0, 50000};
        if (select(0, &rset, nullptr, nullptr, &tv) <= 0)
            return MBEDTLS_ERR_SSL_WANT_READ;
#else
        FD_SET(static_cast<int>(fd), &rset);
        timeval tv{0, 50000};
        if (select(static_cast<int>(fd) + 1, &rset, nullptr, nullptr,
                   &tv) <= 0)
            return MBEDTLS_ERR_SSL_WANT_READ;
#endif
    }
#ifdef _WIN32
    const int n = ::recv(static_cast<SOCKET>(static_cast<std::uintptr_t>(fd)),
                         reinterpret_cast<char*>(buf), static_cast<int>(len), 0);
    if (n > 0) return n;
    if (n == 0) return 0; // peer closed -> CONN_EOF
    const int err = WSAGetLastError();
    if (err == WSAEWOULDBLOCK || err == WSAEINPROGRESS)
        return MBEDTLS_ERR_SSL_WANT_READ;
#else
    const int n = static_cast<int>(::recv(static_cast<int>(fd), buf, len, 0));
    if (n > 0) return n;
    if (n == 0) return 0;
    const int err = errno;
    if (err == EAGAIN || err == EINPROGRESS)
        return MBEDTLS_ERR_SSL_WANT_READ;
#endif
    return MBEDTLS_ERR_NET_RECV_FAILED;
}

// Bounded read used while handshaking is built into sock_recv_cb above.
// The TLS socket is non-blocking in steady state; see TlsSocket::recv.

} // namespace

struct TlsSocket::Impl {
    std::intptr_t             fd = -1;
    bool                      open = false;
    bool                      handshaked = false;
    bool                      inited = false;
    mbedtls_entropy_context   entropy{};
    mbedtls_ctr_drbg_context  drbg{};
    mbedtls_ssl_context       ssl{};
    mbedtls_ssl_config        conf{};
    mbedtls_x509_crt          cacert{};
};

TlsSocket::TlsSocket() : impl_(new Impl) {}

TlsSocket::~TlsSocket() {
    close();
    delete impl_;
}

bool TlsSocket::ok() const noexcept {
    return impl_ && impl_->open && impl_->handshaked;
}

void TlsSocket::close() {
    Impl& s = *impl_;
    // Failed handshakes may leave a parsed CA chain + initialized contexts
    // behind; free by init state, never by handshake state.
    if (s.inited) {
        mbedtls_ssl_free(&s.ssl);
        mbedtls_ssl_config_free(&s.conf);
        mbedtls_x509_crt_free(&s.cacert);
        mbedtls_ctr_drbg_free(&s.drbg);
        mbedtls_entropy_free(&s.entropy);
        s.inited = false;
    }
    s.handshaked = false;
    if (s.open) {
#ifdef _WIN32
        closesocket(static_cast<SOCKET>(static_cast<std::uintptr_t>(s.fd)));
#else
        ::close(static_cast<int>(s.fd));
#endif
        s.open = false;
        s.fd   = -1;
    }
}

bool TlsSocket::connect(const std::string& host, std::uint16_t port) {
    return connect(host, port, TlsVersion::Tls12, nullptr);
}

bool TlsSocket::connect(const std::string& host, std::uint16_t port,
                        TlsVersion version, std::string* error) {
    if (error != nullptr) error->clear();
    if (version != TlsVersion::Tls12) {
        if (error != nullptr) *error =
            "TLS11/TLS/SSL3 unsupported: mbedTLS 3 backend requires TLS12";
        TLS_LOG("tls: requested legacy protocol version - unsupported\n");
        return false;
    }
    Impl& s = *impl_;
#ifdef _WIN32
    wsa();
#endif
    close();

    // --- TCP connect (select-guarded 5 s) ---
    addrinfo  hints{};
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res     = nullptr;
    char      port_s[8];
    std::snprintf(port_s, sizeof(port_s), "%u", static_cast<unsigned>(port));
    if (getaddrinfo(host.c_str(), port_s, &hints, &res) != 0 || !res) {
        if (error != nullptr) *error = "TCP resolve failed";
        return false;
    }

    std::intptr_t fd;
    {
#ifdef _WIN32
        const SOCKET raw = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
        fd = static_cast<std::intptr_t>(raw);
#else
        fd = static_cast<std::intptr_t>(socket(res->ai_family, res->ai_socktype,
                                               res->ai_protocol));
#endif
    }
    if (fd < 0) {
        if (error != nullptr) *error = "socket() failed";
        freeaddrinfo(res);
        return false;
    }
#ifdef _WIN32
    u_long nb = 1;
    ioctlsocket(static_cast<SOCKET>(static_cast<std::uintptr_t>(fd)), FIONBIO, &nb);
    const int cr = ::connect(static_cast<SOCKET>(static_cast<std::uintptr_t>(fd)), res->ai_addr,
                             static_cast<int>(res->ai_addrlen));
    bool up = cr == 0 || WSAGetLastError() == WSAEWOULDBLOCK;
#else
    fcntl(static_cast<int>(fd), F_SETFL, fcntl(static_cast<int>(fd), F_GETFL, 0) | O_NONBLOCK);
    const int cr = ::connect(static_cast<int>(fd), res->ai_addr, res->ai_addrlen);
    bool up = cr == 0 || errno == EINPROGRESS;
#endif
    if (up) {
        fd_set wset;
        FD_ZERO(&wset);
#ifdef _WIN32
        FD_SET(static_cast<SOCKET>(static_cast<std::uintptr_t>(fd)), &wset);
#else
        FD_SET(static_cast<int>(fd), &wset);
#endif
        timeval tv{kHandshakeTimeoutMs / 1000,
                   static_cast<long>((kHandshakeTimeoutMs % 1000) * 1000)};
#ifdef _WIN32
        up = select(0, nullptr, &wset, nullptr, &tv) > 0;
#else
        up = select(static_cast<int>(fd) + 1, nullptr, &wset, nullptr, &tv) > 0;
#endif
    }
    freeaddrinfo(res);
    if (!up) {
        if (error != nullptr) *error = "TCP connect failed or timed out";
#ifdef _WIN32
        closesocket(static_cast<SOCKET>(static_cast<std::uintptr_t>(fd)));
#else
        ::close(static_cast<int>(fd));
#endif
        return false;
    }
    s.fd   = fd;
    s.open = true;

    // --- mbedTLS session ---
    mbedtls_ssl_init(&s.ssl);
    mbedtls_ssl_config_init(&s.conf);
    mbedtls_x509_crt_init(&s.cacert);
    mbedtls_ctr_drbg_init(&s.drbg);
    mbedtls_entropy_init(&s.entropy);
    s.inited = true;

    const char pers[] = "hft-platform-tls";
    if (mbedtls_ctr_drbg_seed(&s.drbg, mbedtls_entropy_func, &s.entropy,
                              reinterpret_cast<const unsigned char*>(pers),
                              sizeof(pers) - 1) != 0) {
        TLS_LOG("tls: ctr_drbg_seed failed\n");
        if (error != nullptr) *error = "ctr_drbg_seed failed";
        close();
        return false;
    }

    const char* ca_path = std::getenv("HFT_CA_BUNDLE");
    if (!ca_path || !*ca_path) ca_path = kDefaultCaBundle;
    if (mbedtls_x509_crt_parse_file(&s.cacert, ca_path) != 0) {
        // The engine runs from build_release/Release while the bundle
        // lives in the repo tree; fall back upward before giving up so a
        // UI-launched engine does not fail on a relative path.
        bool ca_ok = false;
        for (const char* rel :
             {"../../third_party/ca-bundle.crt",
              "../../../third_party/ca-bundle.crt"}) {
            std::FILE* probe = std::fopen(rel, "rb");
            if (probe == nullptr) continue;
            std::fclose(probe);
            if (mbedtls_x509_crt_parse_file(&s.cacert, rel) == 0) {
                ca_ok = true;
                break;
            }
        }
        if (!ca_ok) {
            TLS_LOG("tls: CA bundle parse failed (%s)\n", ca_path);
            if (error != nullptr) *error =
                std::string("CA bundle parse failed: ") + ca_path;
            close();
            return false;
        }
    }

    if (mbedtls_ssl_config_defaults(&s.conf, MBEDTLS_SSL_IS_CLIENT,
                                    MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
        if (error != nullptr) *error = "ssl_config_defaults failed";
        close();
        return false;
    }
    mbedtls_ssl_conf_authmode(&s.conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&s.conf, &s.cacert, nullptr);
    mbedtls_ssl_conf_rng(&s.conf, mbedtls_ctr_drbg_random, &s.drbg);
    // Cap at TLS 1.2 (record layer stable everywhere; mbedTLS also supports
    // 1.3 if enabled later).
    mbedtls_ssl_conf_min_version(&s.conf, MBEDTLS_SSL_MAJOR_VERSION_3,
                                 MBEDTLS_SSL_MINOR_VERSION_3);
    mbedtls_ssl_conf_max_version(&s.conf, MBEDTLS_SSL_MAJOR_VERSION_3,
                                 MBEDTLS_SSL_MINOR_VERSION_3);
    // read_timeout=0 keeps steady-state reads non-blocking (the BIO recv
    // callback returns WANT_READ instead of sleeping). The handshake makes
    // its own bounded select() inside sock_recv_cb.
    mbedtls_ssl_conf_read_timeout(&s.conf, 0);

    if (mbedtls_ssl_setup(&s.ssl, &s.conf) != 0 ||
        mbedtls_ssl_set_hostname(&s.ssl, host.c_str()) != 0) {
        if (error != nullptr) *error = "ssl_setup/set_hostname failed";
        close();
        return false;
    }
    mbedtls_ssl_set_bio(&s.ssl,
                        reinterpret_cast<void*>(static_cast<std::size_t>(s.fd)),
                        sock_send_cb, sock_recv_cb, nullptr);

    // --- handshake (50 ms readability slices, 5 s hard deadline) ---
    int ret = 0;
    {
        HandshakeFlag hs_flag;
        const auto hs_start = std::chrono::steady_clock::now();
        for (;;) {
            ret = mbedtls_ssl_handshake(&s.ssl);
            if (ret == 0) break;
            if (ret == MBEDTLS_ERR_SSL_WANT_READ ||
                ret == MBEDTLS_ERR_SSL_WANT_WRITE) {
                const auto elapsed =
                    std::chrono::steady_clock::now() - hs_start;
                if (elapsed >=
                    std::chrono::milliseconds(kHandshakeTimeoutMs)) {
                    TLS_LOG("tls: handshake timeout\n");
                    if (error != nullptr)
                        *error = "TLS handshake timeout";
                    close();
                    return false;
                }
                continue;
            }
            if (ret == MBEDTLS_ERR_SSL_TIMEOUT) {
                TLS_LOG("tls: handshake timeout\n");
                if (error != nullptr)
                    *error = "TLS handshake timeout";
                close();
                return false;
            }
            TLS_LOG("tls: handshake failed -0x%04X\n",
                    static_cast<unsigned>(-ret));
            if (error != nullptr)
                *error = "TLS handshake failed";
            close();
            return false;
        }
    }
    const std::uint32_t vr = mbedtls_ssl_get_verify_result(&s.ssl);
    if (vr != 0) {
        TLS_LOG("tls: certificate verify failed 0x%08X\n", vr);
        if (error != nullptr) *error = "certificate verify failed";
        close();
        return false;
    }
    s.handshaked = true;
    TLS_LOG("tls: handshake OK (%s)\n", mbedtls_ssl_get_ciphersuite(&s.ssl));
    return true;
}

bool TlsSocket::send_all(const char* data, std::size_t len) {
    Impl& s = *impl_;
    if (!ok()) return false;
    std::size_t off = 0;
    while (off < len) {
        const int n = mbedtls_ssl_write(
            &s.ssl, reinterpret_cast<const unsigned char*>(data + off), len - off);
        if (n > 0) {
            off += static_cast<std::size_t>(n);
            continue;
        }
        if (n == MBEDTLS_ERR_SSL_WANT_WRITE || n == MBEDTLS_ERR_SSL_WANT_READ)
            continue;
        TLS_LOG("tls: write failed -0x%04X\n", static_cast<unsigned>(-n));
        return false;
    }
    return true;
}

int TlsSocket::recv(char* out, std::size_t max) {
    Impl& s = *impl_;
    if (!ok()) return -1;
    const int n = mbedtls_ssl_read(&s.ssl,
                                   reinterpret_cast<unsigned char*>(out), max);
    if (n > 0) return n;
    if (n == MBEDTLS_ERR_SSL_WANT_READ || n == MBEDTLS_ERR_SSL_WANT_WRITE)
        return 0; // nothing available right now
    if (n == MBEDTLS_ERR_SSL_TIMEOUT)
        return 0; // treated as idle, never as a disconnect
    if (n == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || n == MBEDTLS_ERR_SSL_CONN_EOF)
        return -1; // graceful close
    if (n == 0) return -1;
    TLS_LOG("tls: read failed -0x%04X\n", static_cast<unsigned>(-n));
    return -1;
}

} // namespace hft
