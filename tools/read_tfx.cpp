// hft_read_tfx — decode a TickWriter .tfx archive to CSV (R-03).
//
//   hft_read_tfx <file.tfx> [key_path]
//
// Plain files use magic "TFW1" (header 16 bytes, 64-byte records).
// Encrypted files use "TFWE" v2 (header 32 bytes incl. 16-byte IV,
// 96-byte AES-256-CTR + HMAC-SHA256 records). `key_path` defaults to
// state/ticks.key and is only opened for encrypted input.
//
// Output columns (header line included):
//   receive_ns,exchange_ns,venue_id,symbol,bid,ask,bid_size,ask_size
// Prices are exact Px strings (1e-8), sizes %.8f. Exit codes:
//   2 = usage, 3 = bad/corrupt archive, 4 = authentication failure.
#include "hft/tick_crypto.hpp"
#include "hft/tick_writer.hpp"

#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <string>

namespace {

std::string symbol_of(const char* raw, std::size_t n) {
    std::size_t len = 0;
    while (len < n && raw[len] != '\0') ++len;
    std::string out;
    out.reserve(len);
    for (std::size_t i = 0; i < len; ++i) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        out.push_back(c >= 0x20 && c <= 0x7E ? static_cast<char>(c) : '?');
    }
    return out;
}

void print_record(const hft::TickRecord& r) {
    const std::string bid = hft::px_to_string(static_cast<hft::Px>(r.bid));
    const std::string ask = hft::px_to_string(static_cast<hft::Px>(r.ask));
    std::printf("%" PRIu64 ",%" PRIu64 ",%u,%s,%s,%s,%.8f,%.8f\n",
                r.receive_ns, r.exchange_ns, r.venue_id,
                symbol_of(r.symbol, sizeof(r.symbol)).c_str(),
                bid.c_str(), ask.c_str(), r.bid_size, r.ask_size);
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("usage: hft_read_tfx <file.tfx> [key_path]\n");
        return 2;
    }
    const std::string path = argv[1];
    const std::string key_path = argc > 2 ? argv[2] : "state/ticks.key";

    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (f == nullptr) {
        std::printf("cannot open %s\n", path.c_str());
        return 3;
    }
    char magic[4] = {};
    if (std::fread(magic, 1, sizeof(magic), f) != sizeof(magic)) {
        std::printf("short header\n");
        std::fclose(f);
        return 3;
    }
    const bool enc = std::memcmp(magic, "TFWE", 4) == 0;
    const bool plain = std::memcmp(magic, "TFW1", 4) == 0;
    if (!enc && !plain) {
        std::printf("not a .tfx file (magic %.4s)\n", magic);
        std::fclose(f);
        return 3;
    }
    std::uint32_t version = 0;
    std::uint64_t start_ns = 0;
    if (std::fread(&version, sizeof(version), 1, f) != 1 ||
        std::fread(&start_ns, sizeof(start_ns), 1, f) != 1) {
        std::printf("short header\n");
        std::fclose(f);
        return 3;
    }
    if (version != (enc ? 2u : 1u)) {
        std::printf("unsupported version %u\n", version);
        std::fclose(f);
        return 3;
    }
    std::uint8_t iv[16] = {};
    if (enc && std::fread(iv, 1, sizeof(iv), f) != sizeof(iv)) {
        std::printf("short IV\n");
        std::fclose(f);
        return 3;
    }
    hft::TickKey key{};
    if (enc && !hft::load_or_create_tick_key(key_path, key)) {
        std::printf("cannot load tick key %s\n", key_path.c_str());
        std::fclose(f);
        return 3;
    }

    std::printf("receive_ns,exchange_ns,venue_id,symbol,bid,ask,bid_size,ask_size\n");
    std::uint64_t seq = 0;
    std::uint64_t rows = 0;
    if (plain) {
        hft::TickRecord r{};
        while (std::fread(&r, sizeof(r), 1, f) == 1) {
            print_record(r);
            ++rows;
        }
    } else {
        std::uint8_t sealed[hft::kTickSealedSize] = {};
        while (std::fread(sealed, 1, sizeof(sealed), f) == sizeof(sealed)) {
            hft::TickRecord r{};
            if (!hft::open_tick_record(key, iv, seq, sealed, &r)) {
                std::printf("tamper detected at record %" PRIu64 "\n", seq);
                std::fclose(f);
                return 4;
            }
            print_record(r);
            ++seq;
            ++rows;
        }
    }
    std::fclose(f);
    std::fprintf(stderr, "decoded %" PRIu64 " record(s)\n", rows);
    return 0;
}
