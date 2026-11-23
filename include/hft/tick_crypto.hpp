#pragma once
// Optional at-rest encryption for the tick archive (roadmap #17).
//
// Encrypted files use magic "TFWE", version 2, a 16-byte per-file IV, then
// per-record blocks of 64 bytes AES-256-CTR ciphertext + 32 bytes
// HMAC-SHA256 tag (96 bytes total). Keys are random per installation and
// stored wrapped (DPAPI on Windows) in the key file; on non-Windows the file
// stores the hex key directly (documented limitation for development hosts).
//
// Crypto primitives: vendored mbedTLS (AES-CTR + SHA-256 HMAC).
#include <cstddef>
#include <cstdint>
#include <string>

namespace hft {

struct TickKey {
    std::uint8_t aes[32] = {};
    std::uint8_t mac[32] = {};
    bool valid = false;
};

// Fresh random key material (std::random_device; OS entropy).
TickKey random_tick_key();

// Wrap/unwrap a key for storage. Windows: hex -> DPAPI base64 ("DPAPI|").
// Other platforms: plain hex with a "HEX|" marker.
std::string wrap_tick_key(const TickKey& key);
bool unwrap_tick_key(const std::string& stored, TickKey& out);

// Load the wrapped key at `path`, creating it (and parent dir) when absent.
bool load_or_create_tick_key(const std::string& path, TickKey& out);

// Fill `len` bytes from the OS entropy source (IVs, key material).
void random_bytes(void* dst, std::size_t len);

// Seal 64 plaintext record bytes -> 96 bytes (ciphertext || HMAC tag).
// `seq` is the record index in the file; `iv` the 16-byte file IV.
bool seal_tick_record(const TickKey& key, const std::uint8_t iv[16],
                      std::uint64_t seq, const void* plain64, void* out96);

// Verify + decrypt a 96-byte sealed block. False on HMAC mismatch/corruption.
bool open_tick_record(const TickKey& key, const std::uint8_t iv[16],
                      std::uint64_t seq, const void* in96, void* plain64);

constexpr std::size_t kTickPlainSize  = 64;
constexpr std::size_t kTickSealedSize = 96;

} // namespace hft