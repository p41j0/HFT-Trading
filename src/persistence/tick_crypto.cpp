#include "hft/tick_crypto.hpp"

#include "hft/connections.hpp" // dpapi_protect / dpapi_unprotect (Windows)

#include <mbedtls/aes.h>
#include <mbedtls/md.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <random>
#include <vector>

namespace hft {

namespace {

void write_be64(std::uint8_t* p, std::uint64_t v) {
    for (int i = 7; i >= 0; --i) {
        p[i] = static_cast<std::uint8_t>(v & 0xFF);
        v >>= 8;
    }
}

std::uint64_t read_be64(const std::uint8_t* p) {
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v = (v << 8) | p[i];
    return v;
}

// CTR counter block = file IV with the last 8 bytes incremented by seq.
void counter_block(const std::uint8_t iv[16], std::uint64_t seq,
                   std::uint8_t block[16]) {
    std::memcpy(block, iv, 16);
    write_be64(block + 8, read_be64(iv + 8) + seq);
}

std::string to_hex(const std::uint8_t* d, std::size_t n) {
    static const char* t = "0123456789abcdef";
    std::string s;
    s.reserve(n * 2);
    for (std::size_t i = 0; i < n; ++i) {
        s += t[d[i] >> 4];
        s += t[d[i] & 0xF];
    }
    return s;
}

bool from_hex(const std::string& s, std::uint8_t* out, std::size_t n) {
    if (s.size() != n * 2) return false;
    const auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (std::size_t i = 0; i < n; ++i) {
        const int hi = nib(s[i * 2]);
        const int lo = nib(s[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<std::uint8_t>((hi << 4) | lo);
    }
    return true;
}

} // namespace

void random_bytes(void* dst, std::size_t len) {
    std::random_device rd;
    auto* p = static_cast<std::uint8_t*>(dst);
    for (std::size_t i = 0; i < len; ++i) p[i] = static_cast<std::uint8_t>(rd() & 0xFF);
}

TickKey random_tick_key() {
    TickKey k{};
    random_bytes(k.aes, sizeof(k.aes));
    random_bytes(k.mac, sizeof(k.mac));
    k.valid = true;
    return k;
}

std::string wrap_tick_key(const TickKey& key) {
    std::uint8_t both[64] = {};
    std::memcpy(both, key.aes, 32);
    std::memcpy(both + 32, key.mac, 32);
    const std::string hex = to_hex(both, sizeof(both));
#ifdef _WIN32
    return dpapi_protect(hex);
#else
    return "HEX|" + hex;
#endif
}

bool unwrap_tick_key(const std::string& stored, TickKey& out) {
    std::string hex;
#ifdef _WIN32
    hex = dpapi_unprotect(stored);
#else
    if (stored.rfind("HEX|", 0) == 0)
        hex = stored.substr(4);
    else
        hex = stored;
#endif
    std::uint8_t both[64] = {};
    if (!from_hex(hex, both, sizeof(both))) return false;
    std::memcpy(out.aes, both, 32);
    std::memcpy(out.mac, both + 32, 32);
    out.valid = true;
    return true;
}

bool load_or_create_tick_key(const std::string& path, TickKey& out) {
    if (path.empty()) return false;
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (f != nullptr) {
        std::string stored;
        char buf[512];
        std::size_t n = 0;
        while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) stored.append(buf, n);
        std::fclose(f);
        return unwrap_tick_key(stored, out);
    }
    // create: parent dirs + fresh key
    std::error_code ec;
    const auto parent = std::filesystem::path(path).parent_path();
    if (!parent.empty()) std::filesystem::create_directories(parent, ec);
    const TickKey k = random_tick_key();
    const std::string stored = wrap_tick_key(k);
    f = std::fopen(path.c_str(), "wb");
    if (f == nullptr) return false;
    std::fwrite(stored.data(), 1, stored.size(), f);
    std::fclose(f);
    out = k;
    return true;
}

bool seal_tick_record(const TickKey& key, const std::uint8_t iv[16],
                      std::uint64_t seq, const void* plain64, void* out96) {
    if (!key.valid || plain64 == nullptr || out96 == nullptr) return false;
    std::uint8_t counter[16];
    counter_block(iv, seq, counter);
    std::uint8_t stream[16] = {};
    std::size_t nc_off = 0;
    mbedtls_aes_context aes;
    mbedtls_aes_init(&aes);
    if (mbedtls_aes_setkey_enc(&aes, key.aes, 256) != 0) {
        mbedtls_aes_free(&aes);
        return false;
    }
    auto* out = static_cast<std::uint8_t*>(out96);
    if (mbedtls_aes_crypt_ctr(&aes, kTickPlainSize, &nc_off, counter, stream,
                              static_cast<const std::uint8_t*>(plain64),
                              out) != 0) {
        mbedtls_aes_free(&aes);
        return false;
    }
    mbedtls_aes_free(&aes);
    const mbedtls_md_info_t* md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (md == nullptr) return false;
    if (mbedtls_md_hmac(md, key.mac, sizeof(key.mac), out, kTickPlainSize,
                        out + kTickPlainSize) != 0)
        return false;
    return true;
}

bool open_tick_record(const TickKey& key, const std::uint8_t iv[16],
                      std::uint64_t seq, const void* in96, void* plain64) {
    if (!key.valid || in96 == nullptr || plain64 == nullptr) return false;
    const auto* in = static_cast<const std::uint8_t*>(in96);
    const mbedtls_md_info_t* md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (md == nullptr) return false;
    std::uint8_t tag[32] = {};
    if (mbedtls_md_hmac(md, key.mac, sizeof(key.mac), in, kTickPlainSize,
                        tag) != 0)
        return false;
    std::uint8_t diff = 0;
    for (std::size_t i = 0; i < sizeof(tag); ++i)
        diff |= static_cast<std::uint8_t>(tag[i] ^ in[kTickPlainSize + i]);
    if (diff != 0) return false; // tampered or wrong key

    std::uint8_t counter[16];
    counter_block(iv, seq, counter);
    std::uint8_t stream[16] = {};
    std::size_t nc_off = 0;
    mbedtls_aes_context aes;
    mbedtls_aes_init(&aes);
    if (mbedtls_aes_setkey_enc(&aes, key.aes, 256) != 0) {
        mbedtls_aes_free(&aes);
        return false;
    }
    const int rc = mbedtls_aes_crypt_ctr(&aes, kTickPlainSize, &nc_off, counter,
                                         stream, in, static_cast<std::uint8_t*>(plain64));
    mbedtls_aes_free(&aes);
    return rc == 0;
}

} // namespace hft