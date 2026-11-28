#pragma once
// Minimal TLS 1.2 client (vendored mbedTLS backend, see tls_mbedtls.cpp).
// Used by the cTrader Open API connector (port 5035) and the optional FIX
// quote/trade TLS transport (S24). Trust comes from third_party/ca-bundle.crt
// (override with HFT_CA_BUNDLE), not the OS certificate store.
#include <cstddef>
#include <cstdint>
#include <string>

namespace hft {

// S24: minimum protocol accepted by the TLS handshake. The FIX transport
// (quote and trade) chooses one per session; the default is TLS 1.2.
enum class TlsVersion : std::uint8_t {
    Tls12,
    Tls11,
    Tls10,
    Ssl3,
};

class TlsSocket {
public:
    TlsSocket();
    ~TlsSocket();
    TlsSocket(const TlsSocket&)            = delete;
    TlsSocket& operator=(const TlsSocket&) = delete;

    // Blocking TCP connect (5 s timeout) + TLS handshake with automatic
    // certificate validation against the system store.
    bool connect(const std::string& host, std::uint16_t port);
    bool connect(const std::string& host, std::uint16_t port,
                 TlsVersion version, std::string* error = nullptr);

    // Pull decrypted plaintext: copies at most `max` bytes into out.
    // Returns bytes copied (0 = nothing available right now, -1 = error or
    // connection closed). Call repeatedly until 0 to drain.
    int recv(char* out, std::size_t max);

    // Encrypts and sends the whole buffer. false on failure.
    bool send_all(const char* data, std::size_t len);

    void close();
    bool ok() const noexcept; // connected AND handshake complete

private:
    bool send_raw(const char* d, std::size_t n); // raw TCP write (no TLS record)
    struct Impl;
    Impl* impl_ = nullptr;
};

} // namespace hft
