// TlsSocket — Windows SChannel stream client (see tls_socket.hpp).
// Handshake runs on a select-guarded blocking socket; the socket is then
// switched to non-blocking so poll()-driven recv() never stalls the feed
// thread on a silent server.
#define SECURITY_WIN32
#include "hft/tls_socket.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <security.h>
#include <schannel.h>
#include <sspi.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace hft {

namespace {
// One shared WSA init for the process.
struct WsaInit {
    WsaInit() { WSAStartup(MAKEWORD(2, 2), &data); }
    ~WsaInit() { WSACleanup(); }
    WSADATA data;
};
WsaInit& wsa() {
    static WsaInit init;
    return init;
}

#ifndef SP_PROT_TLS1_3_CLIENT
#define SP_PROT_TLS1_3_CLIENT 0x00000400
#endif
#ifndef ISC_REQ_EXTENDIBLE_WARNING
#define ISC_REQ_EXTENDIBLE_WARNING 0x01000000
#endif

#ifdef HFT_TLS_DEBUG
#define TLS_LOG(...) do { std::fprintf(stderr, __VA_ARGS__); } while (0)
#else
#define TLS_LOG(...)
#endif

constexpr int          kHandshakeTimeoutSec = 5;
constexpr int          kMaxHandshakeSteps   = 24;
constexpr std::size_t  kRawChunk            = 16384;
} // namespace

struct TlsSocket::Impl {
    SOCKET                    sock = INVALID_SOCKET;
    CredHandle                cred{};
    CtxtHandle                ctx{};
    bool                      cred_acquired  = false;
    bool                      ctx_started    = false;
    bool                      handshake_done = false;
    SecPkgContext_StreamSizes sizes{};
    std::string               raw;   // undecrypted ciphertext pending
    std::string               plain; // decrypted plaintext pending
};

TlsSocket::TlsSocket() : impl_(new Impl) {}

TlsSocket::~TlsSocket() {
    close();
    delete impl_;
}

bool TlsSocket::ok() const noexcept {
    return impl_ && impl_->sock != INVALID_SOCKET && impl_->handshake_done;
}

void TlsSocket::close() {
    if (!impl_) return;
    Impl& s = *impl_;
    if (s.ctx_started) {
        DeleteSecurityContext(&s.ctx);
        s.ctx_started = false;
    }
    if (s.cred_acquired) {
        FreeCredentialHandle(&s.cred);
        s.cred_acquired = false;
    }
    if (s.sock != INVALID_SOCKET) {
        closesocket(s.sock);
        s.sock = INVALID_SOCKET;
    }
    s.handshake_done = false;
    s.raw.clear();
    s.plain.clear();
}

bool TlsSocket::connect(const std::string& host, std::uint16_t port) {
    Impl& s = *impl_;
    wsa();
    close();

    // --- TCP connect with a select-guarded timeout ---
    addrinfo  hints{};
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res     = nullptr;
    char      port_s[8];
    std::snprintf(port_s, sizeof(port_s), "%u", static_cast<unsigned>(port));
    if (getaddrinfo(host.c_str(), port_s, &hints, &res) != 0 || !res) return false;

    SOCKET sock = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (sock == INVALID_SOCKET) {
        freeaddrinfo(res);
        return false;
    }
    u_long nb = 1;
    ioctlsocket(sock, FIONBIO, &nb);
    const int cr = ::connect(sock, res->ai_addr, static_cast<int>(res->ai_addrlen));
    bool up = cr == 0 || WSAGetLastError() == WSAEWOULDBLOCK;
    if (up) {
        fd_set wset;
        FD_ZERO(&wset);
        FD_SET(sock, &wset);
        timeval tv{kHandshakeTimeoutSec, 0};
        up = select(0, nullptr, &wset, nullptr, &tv) > 0;
    }
    freeaddrinfo(res);
    if (!up) {
        TLS_LOG("tls: TCP connect to %s:%u failed (err=%d)\n", host.c_str(),
                static_cast<unsigned>(port), WSAGetLastError());
        closesocket(sock);
        return false;
    }
    TLS_LOG("tls: TCP connected to %s:%u\n", host.c_str(),
            static_cast<unsigned>(port));
    s.sock = sock;

    // --- credentials: TLS 1.2 client, system cert validation ---
    // TLS 1.3 is deliberately disabled: SChannel's TLS 1.3 record layer
    // (EncryptMessage) is unreliable in several Windows builds — it fails
    // with SEC_E_ENCRYPT_FAILURE right after the handshake. TLS 1.2 is
    // accepted by demo.ctraderapi.com and hftfeed-grade endpoints.
    // SCH_USE_STRONG_CRYPTO excludes CBC/weak suites (same flag .NET sets);
    // this machine's CBC record encryption fails with ENCRYPT_FAILURE, GCM
    // suites work.
    SCHANNEL_CRED sc{};
    sc.dwVersion             = SCHANNEL_CRED_VERSION;
    sc.grbitEnabledProtocols = SP_PROT_TLS1_2_CLIENT;
#ifndef SCH_USE_STRONG_CRYPTO
#define SCH_USE_STRONG_CRYPTO 0x00400000
#endif
    sc.dwFlags = SCH_USE_STRONG_CRYPTO;
    TimeStamp exp{};
    SECURITY_STATUS st = AcquireCredentialsHandleA(
        nullptr, const_cast<SEC_CHAR*>(UNISP_NAME_A), SECPKG_CRED_OUTBOUND,
        nullptr, &sc, nullptr, nullptr, &s.cred, &exp);
    if (st != SEC_E_OK) {
        closesocket(s.sock);
        s.sock = INVALID_SOCKET;
        return false;
    }
    s.cred_acquired = true;

    // --- handshake loop ---
    std::string in_tok; // server bytes pending for InitializeSecurityContext
    for (int step = 0; step < kMaxHandshakeSteps && !s.handshake_done; ++step) {
        SecBuffer in[2]  = {{static_cast<unsigned long>(in_tok.size()),
                             SECBUFFER_TOKEN,
                             in_tok.empty() ? nullptr : &in_tok[0]},
                            {0, SECBUFFER_EMPTY, nullptr}};
        SecBuffer out[2] = {{0, SECBUFFER_TOKEN, nullptr},
                            {0, SECBUFFER_EMPTY, nullptr}};
        SecBufferDesc in_desc{SECBUFFER_VERSION, 2, in};
        SecBufferDesc out_desc{SECBUFFER_VERSION, 2, out};

        DWORD attrs = 0;
        st = InitializeSecurityContextA(
            &s.cred, s.ctx_started ? &s.ctx : nullptr,
            const_cast<SEC_CHAR*>(host.c_str()),
            ISC_REQ_STREAM | ISC_REQ_CONFIDENTIALITY | ISC_REQ_REPLAY_DETECT |
                ISC_REQ_SEQUENCE_DETECT | ISC_REQ_ALLOCATE_MEMORY |
                ISC_REQ_EXTENDIBLE_WARNING,
            0, SECURITY_NATIVE_DREP, s.ctx_started ? &in_desc : nullptr, 0,
            &s.ctx, &out_desc, &attrs, nullptr);
        s.ctx_started = true;
        TLS_LOG("tls: ISC step %d status 0x%08lX out=%lu\n", step, st,
                out[0].cbBuffer);

        if (out[0].cbBuffer > 0 && out[0].pvBuffer) {
            const bool sent = send_raw(static_cast<const char*>(out[0].pvBuffer),
                                       out[0].cbBuffer);
            FreeContextBuffer(out[0].pvBuffer);
            if (!sent) {
                close();
                return false;
            }
        }

        if (st == SEC_E_OK) {
            // done; SECBUFFER_EXTRA holds post-handshake application bytes
            if (in[1].BufferType == SECBUFFER_EXTRA && in[1].cbBuffer > 0) {
                const std::size_t keep = in[1].cbBuffer;
                s.raw.assign(in_tok.data() + (in_tok.size() - keep), keep);
            } else {
                s.raw.clear();
            }
            if (QueryContextAttributesA(&s.ctx, SECPKG_ATTR_STREAM_SIZES,
                                        &s.sizes) != SEC_E_OK) {
                close();
                return false;
            }
#ifdef SECPKG_ATTR_CONNECTION_INFO
            {
                SecPkgContext_ConnectionInfo ci{};
                if (QueryContextAttributesA(&s.ctx, SECPKG_ATTR_CONNECTION_INFO,
                                            &ci) == SEC_E_OK)
                    TLS_LOG("tls: cipher 0x%08X hash 0x%08X (%lu/%lu)\n",
                            ci.aiCipher, ci.aiHash,
                            static_cast<unsigned long>(ci.dwCipherStrength),
                            static_cast<unsigned long>(ci.dwHashStrength));
            }
#endif
            s.handshake_done = true;
            // Process any post-handshake records the server already sent
            // (session tickets etc.) so the context is fully operational.
            for (int d = 0; d < 8 && !s.raw.empty(); ++d) {
                SecBuffer dbufs[4] = {
                    {static_cast<unsigned long>(s.raw.size()), SECBUFFER_DATA,
                     &s.raw[0]},
                    {0, SECBUFFER_EMPTY, nullptr},
                    {0, SECBUFFER_EMPTY, nullptr},
                    {0, SECBUFFER_EMPTY, nullptr}};
                SecBufferDesc  ddesc{SECBUFFER_VERSION, 4, dbufs};
                unsigned long  dqop = 0;
                const SECURITY_STATUS dst =
                    DecryptMessage(&s.ctx, &ddesc, 0, &dqop);
                TLS_LOG("tls: post-hs decrypt %d: 0x%08lX (%zu bytes in)\n", d,
                        dst, s.raw.size());
                if (dst == SEC_E_INCOMPLETE_MESSAGE) break;
                if (dst != SEC_E_OK && dst != SEC_I_CONTEXT_EXPIRED) break;
                std::size_t consumed = s.raw.size();
                if (dbufs[3].BufferType == SECBUFFER_EXTRA && dbufs[3].cbBuffer > 0)
                    consumed = s.raw.size() - dbufs[3].cbBuffer;
                s.raw.erase(0, consumed);
                if (dst == SEC_I_CONTEXT_EXPIRED) break;
            }
            u_long nb2 = 1;
            ioctlsocket(s.sock, FIONBIO, &nb2); // non-blocking for poll-driven I/O
            return true;
        }
        if (st == SEC_I_CONTINUE_NEEDED || st == SEC_E_INCOMPLETE_MESSAGE ||
            st == SEC_I_CONTEXT_EXPIRED) {
            bool need_more;
            if (st == SEC_E_INCOMPLETE_MESSAGE) {
                // nothing was consumed — retain the WHOLE input buffer and
                // append more server bytes on the next call
                need_more = true;
            } else {
                // consumed; keep only the unconsumed EXTRA tail
                if (in[1].BufferType == SECBUFFER_EXTRA && in[1].cbBuffer > 0) {
                    const std::size_t keep = in[1].cbBuffer;
                    in_tok.assign(in_tok.data() + (in_tok.size() - keep), keep);
                } else {
                    in_tok.clear();
                }
                need_more = in_tok.empty() || in_tok.size() < 4;
            }
            if (need_more) {
                // read more server bytes (select + recv, 5s guard)
                fd_set rset;
                FD_ZERO(&rset);
                FD_SET(s.sock, &rset);
                timeval tv{kHandshakeTimeoutSec, 0};
                if (select(0, &rset, nullptr, nullptr, &tv) <= 0) {
                    TLS_LOG("tls: handshake read timeout\n");
                    close();
                    return false;
                }
                char tmp[kRawChunk];
                const int n = ::recv(s.sock, tmp, sizeof(tmp), 0);
                if (n <= 0) {
                    TLS_LOG("tls: handshake recv failed err=%d\n", WSAGetLastError());
                    close();
                    return false;
                }
                in_tok.append(tmp, static_cast<std::size_t>(n));
            }
            continue;
        }
        close();
        return false;
    }

    close();
    return false;
}

bool TlsSocket::send_raw(const char* d, std::size_t n) {
    Impl&       s   = *impl_;
    std::size_t off = 0;
    while (off < n) {
        const int k = send(s.sock, d + off, static_cast<int>(n - off), 0);
        if (k > 0) {
            off += static_cast<std::size_t>(k);
            continue;
        }
        const int err = WSAGetLastError();
        if (err == WSAEWOULDBLOCK || err == WSAEINPROGRESS) {
            fd_set wset; // non-blocking socket: wait briefly for writability
            FD_ZERO(&wset);
            FD_SET(s.sock, &wset);
            timeval tv{2, 0};
            if (select(0, nullptr, &wset, nullptr, &tv) <= 0) {
                TLS_LOG("tls: raw send wait timeout\n");
                return false;
            }
            continue;
        }
        TLS_LOG("tls: raw send failed err=%d\n", err);
        return false;
    }
    return true;
}

bool TlsSocket::send_all(const char* data, std::size_t len) {
    Impl& s = *impl_;
    if (!ok()) return false;

    const unsigned long max_msg =
        s.sizes.cbMaximumMessage ? s.sizes.cbMaximumMessage : 16384;
    std::size_t off = 0;
    while (off < len) {
        const unsigned long chunk = static_cast<unsigned long>(
            std::min<std::size_t>(len - off, max_msg));

        // header + data + trailer MUST be one contiguous memory region
        // (SChannel requirement); encrypt in place and send the whole record.
        const std::size_t total =
            static_cast<std::size_t>(s.sizes.cbHeader) + chunk +
            static_cast<std::size_t>(s.sizes.cbTrailer);
        std::string rec(total, '\0');
        char* base = &rec[0];
        std::memcpy(base + s.sizes.cbHeader, data + off, chunk);

        SecBuffer bufs[4] = {
            {s.sizes.cbHeader, SECBUFFER_STREAM, base}, // header
            {chunk, SECBUFFER_DATA, base + s.sizes.cbHeader}, // payload
            {s.sizes.cbTrailer, SECBUFFER_STREAM,
             base + s.sizes.cbHeader + chunk}, // trailer
            {0, SECBUFFER_EMPTY, nullptr}};
        SecBufferDesc desc{SECBUFFER_VERSION, 4, bufs};
        const SECURITY_STATUS es = EncryptMessage(&s.ctx, 0, &desc, 0);
        if (es != SEC_E_OK) {
            TLS_LOG("tls: EncryptMessage failed 0x%08lX (hdr=%lu body=%lu trl=%lu)\n",
                    es, s.sizes.cbHeader, chunk, s.sizes.cbTrailer);
            return false;
        }
        if (!send_raw(base, total)) return false;
        off += chunk;
    }
    return true;
}

int TlsSocket::recv(char* out, std::size_t max) {
    Impl& s = *impl_;
    if (!ok()) return -1;

    // 1. serve already-decrypted plaintext first (never blocks)
    if (!s.plain.empty()) {
        const std::size_t n = std::min<std::size_t>(max, s.plain.size());
        std::memcpy(out, s.plain.data(), n);
        s.plain.erase(0, n);
        return static_cast<int>(n);
    }

    // 2. pull more ciphertext when needed (non-blocking socket, poll style)
    char tmp[kRawChunk];
    if (s.raw.empty()) {
        fd_set rset;
        FD_ZERO(&rset);
        FD_SET(s.sock, &rset);
        timeval tv{0, 0};
        if (select(0, &rset, nullptr, nullptr, &tv) > 0) {
            const int n = ::recv(s.sock, tmp, sizeof(tmp), 0);
            if (n > 0) {
                s.raw.append(tmp, static_cast<std::size_t>(n));
            } else if (n == 0) {
                return -1; // graceful close
            } else if (WSAGetLastError() != WSAEWOULDBLOCK) {
                return -1;
            }
        }
        if (s.raw.empty()) return 0;
    }

    // 3. decrypt whatever is buffered
    for (;;) {
        SecBuffer bufs[4] = {
            {static_cast<unsigned long>(s.raw.size()), SECBUFFER_DATA,
             s.raw.empty() ? nullptr : &s.raw[0]},
            {0, SECBUFFER_EMPTY, nullptr},
            {0, SECBUFFER_EMPTY, nullptr},
            {0, SECBUFFER_EMPTY, nullptr}};
        SecBufferDesc  desc{SECBUFFER_VERSION, 4, bufs};
        unsigned long  qop = 0;
        const SECURITY_STATUS st = DecryptMessage(&s.ctx, &desc, 0, &qop);

        if (st == SEC_E_INCOMPLETE_MESSAGE) {
            fd_set rset;
            FD_ZERO(&rset);
            FD_SET(s.sock, &rset);
            timeval tv{0, 0};
            if (select(0, &rset, nullptr, nullptr, &tv) <= 0) return 0;
            const int n = ::recv(s.sock, tmp, sizeof(tmp), 0);
            if (n > 0) {
                s.raw.append(tmp, static_cast<std::size_t>(n));
                continue;
            }
            if (n == 0) return -1;
            return WSAGetLastError() == WSAEWOULDBLOCK ? 0 : -1;
        }
        if (st == SEC_E_OK || st == SEC_I_CONTEXT_EXPIRED) {
            // output buffers: [0]=header, [1]=data, [2]=trailer, [3]=extra
            if (bufs[1].BufferType == SECBUFFER_DATA && bufs[1].cbBuffer > 0)
                s.plain.append(static_cast<const char*>(bufs[1].pvBuffer),
                               bufs[1].cbBuffer);
            std::size_t consumed = s.raw.size();
            if (bufs[3].BufferType == SECBUFFER_EXTRA && bufs[3].cbBuffer > 0)
                consumed = s.raw.size() - bufs[3].cbBuffer;
            s.raw.erase(0, consumed);
            if (s.plain.empty()) {
                if (st == SEC_I_CONTEXT_EXPIRED) return -1; // closed by peer
                return 0;
            }
            const std::size_t n = std::min<std::size_t>(max, s.plain.size());
            std::memcpy(out, s.plain.data(), n);
            s.plain.erase(0, n);
            return static_cast<int>(n);
        }
        return -1; // decrypt failure
    }
}

} // namespace hft
