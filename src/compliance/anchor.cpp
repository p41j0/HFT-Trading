#include "hft/compliance.hpp"

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/ecp.h>
#include <mbedtls/entropy.h>
#include <mbedtls/error.h>
#include <mbedtls/pk.h>
#include <mbedtls/sha256.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

namespace hft {

namespace {

std::vector<std::string> split_char(const std::string& line, char sep) {
    std::vector<std::string> f;
    std::size_t start = 0;
    while (true) {
        const std::size_t c = line.find(sep, start);
        if (c == std::string::npos) {
            f.push_back(line.substr(start));
            break;
        }
        f.push_back(line.substr(start, c - start));
        start = c + 1;
    }
    return f;
}

bool parse_u64(const std::string& s, std::uint64_t* out) {
    if (s.empty() || out == nullptr) return false;
    errno = 0;
    char* end = nullptr;
    const unsigned long long v = std::strtoull(s.c_str(), &end, 10);
    if (errno != 0 || end == s.c_str() || *end != '\0') return false;
    *out = static_cast<std::uint64_t>(v);
    return true;
}

bool is_hex(const std::string& s) {
    if (s.size() % 2 != 0) return false;
    for (const char c : s) {
        const bool ok = (c >= '0' && c <= '9') ||
                        (c >= 'a' && c <= 'f') ||
                        (c >= 'A' && c <= 'F');
        if (!ok) return false;
    }
    return true;
}

std::vector<unsigned char> unhex(const std::string& s) {
    std::vector<unsigned char> out;
    out.reserve(s.size() / 2);
    const auto nib = [](char c) -> unsigned char {
        if (c >= '0' && c <= '9') return static_cast<unsigned char>(c - '0');
        if (c >= 'a' && c <= 'f') return static_cast<unsigned char>(c - 'a' + 10);
        return static_cast<unsigned char>(c - 'A' + 10);
    };
    for (std::size_t i = 0; i + 1 < s.size(); i += 2)
        out.push_back(static_cast<unsigned char>((nib(s[i]) << 4) | nib(s[i + 1])));
    return out;
}

std::string hex_of(const unsigned char* d, std::size_t n) {
    static const char* t = "0123456789abcdef";
    std::string s;
    s.reserve(n * 2);
    for (std::size_t i = 0; i < n; ++i) {
        s += t[d[i] >> 4];
        s += t[d[i] & 0xF];
    }
    return s;
}

void set_err(std::string* err, const std::string& text) {
    if (err != nullptr) *err = text;
}

std::string pk_error(const char* what, int rc) {
    char buf[160] = {};
    mbedtls_strerror(rc, buf, sizeof(buf));
    std::string s(what);
    s += ": ";
    s += buf;
    return s;
}

struct RngCtx {
    mbedtls_entropy_context entropy{};
    mbedtls_ctr_drbg_context ctr{};
    bool ok = false;

    RngCtx() {
        mbedtls_entropy_init(&entropy);
        mbedtls_ctr_drbg_init(&ctr);
        static const char pers[] = "hft-compliance-anchor";
        ok = mbedtls_ctr_drbg_seed(
                 &ctr, mbedtls_entropy_func, &entropy,
                 reinterpret_cast<const unsigned char*>(pers),
                 sizeof(pers) - 1) == 0;
    }
    ~RngCtx() {
        mbedtls_ctr_drbg_free(&ctr);
        mbedtls_entropy_free(&entropy);
    }
    RngCtx(const RngCtx&) = delete;
    RngCtx& operator=(const RngCtx&) = delete;

    static int callback(void* p, unsigned char* out, std::size_t n) {
        return mbedtls_ctr_drbg_random(
            static_cast<mbedtls_ctr_drbg_context*>(p), out, n);
    }
};

bool write_text(const std::string& path, const std::string& data,
                bool private_file, std::string* err) {
    std::error_code fs_ec;
    const auto parent = std::filesystem::path(path).parent_path();
    if (!parent.empty())
        std::filesystem::create_directories(parent, fs_ec);
    if (fs_ec) {
        set_err(err, "cannot create directory for " + path + ": " +
                        fs_ec.message());
        return false;
    }
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) {
        set_err(err, "cannot write " + path);
        return false;
    }
    f.write(data.data(), static_cast<std::streamsize>(data.size()));
    f.flush();
    if (!f) {
        set_err(err, "write failed for " + path);
        return false;
    }
    if (private_file) {
        std::error_code pec;
        std::filesystem::permissions(
            path,
            std::filesystem::perms::owner_read |
                std::filesystem::perms::owner_write,
            std::filesystem::perm_options::replace, pec);
    }
    return true;
}

bool sign_body(const std::string& key_path, const std::string& body,
               std::string* sig_hex, std::string* err) {
    RngCtx rng;
    if (!rng.ok) {
        set_err(err, "signing RNG init failed");
        return false;
    }
    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    int rc = mbedtls_pk_parse_keyfile(
        &pk, key_path.c_str(), nullptr, RngCtx::callback, &rng.ctr);
    if (rc != 0) {
        mbedtls_pk_free(&pk);
        set_err(err, pk_error("cannot load anchor private key", rc));
        return false;
    }
    unsigned char digest[32] = {};
    mbedtls_sha256(
        reinterpret_cast<const unsigned char*>(body.data()), body.size(),
        digest, 0);
    unsigned char sig[512] = {};
    std::size_t sig_len = 0;
    rc = mbedtls_pk_sign(&pk, MBEDTLS_MD_SHA256, digest, sizeof(digest), sig,
                         sizeof(sig), &sig_len, RngCtx::callback, &rng.ctr);
    mbedtls_pk_free(&pk);
    if (rc != 0) {
        set_err(err, pk_error("anchor signing failed", rc));
        return false;
    }
    *sig_hex = hex_of(sig, sig_len);
    return true;
}

bool verify_body(mbedtls_pk_context& pk, const std::string& body,
                 const std::string& sig_hex) {
    if (sig_hex == "-" || !is_hex(sig_hex)) return false;
    const auto sig = unhex(sig_hex);
    if (sig.empty()) return false;
    unsigned char digest[32] = {};
    mbedtls_sha256(
        reinterpret_cast<const unsigned char*>(body.data()), body.size(),
        digest, 0);
    return mbedtls_pk_verify(&pk, MBEDTLS_MD_SHA256, digest,
                             sizeof(digest), sig.data(), sig.size()) == 0;
}

} // namespace

void ComplianceLog::set_anchor(ComplianceAnchor* anchor, std::size_t every) {
    anchor_ = anchor;
    anchor_every_ = every;
}

bool ComplianceLog::anchor_now(std::string* err) {
    if (anchor_ == nullptr) {
        set_err(err, "no anchor");
        return false;
    }
    return anchor_->append(events_, prev_hash_, now_ns(), err);
}

bool ComplianceAnchor::present() const {
    if (path_.empty()) return false;
    std::error_code ec;
    return std::filesystem::exists(path_, ec);
}

bool ComplianceAnchor::load_tail(std::string* err) {
    last_count_ = 0;
    last_hash_ = "GENESIS_A";
    checkpoints_ = 0;
    if (path_.empty()) return true;
    std::ifstream f(path_);
    if (!f) return true; // fresh anchor log
    std::string line;
    std::string prev_record = "GENESIS_A";
    while (std::getline(f, line)) {
        if (line.empty() || line == "HFTANCHOR1") continue;
        const auto fld = split_char(line, '|');
        std::uint64_t count = 0;
        if (fld.size() != 7 || fld[0] != "A" || fld[1] != "1" ||
            !parse_u64(fld[2], &count) || count <= last_count_ ||
            fld[3].size() != 64 || !is_hex(fld[3]) ||
            fld[5] != prev_record) {
            set_err(err, "malformed anchor record");
            tail_ok_ = false;
            return false;
        }
        last_count_ = count;
        last_hash_ = sha256_hex(line);
        prev_record = last_hash_;
        ++checkpoints_;
    }
    return true;
}

bool ComplianceAnchor::generate_keypair(const std::string& private_path,
                                        const std::string& public_path,
                                        std::string* err) {
    if (private_path.empty() || public_path.empty()) {
        set_err(err, "key paths must not be empty");
        return false;
    }
    std::error_code ec;
    if (std::filesystem::exists(private_path, ec) ||
        std::filesystem::exists(public_path, ec)) {
        set_err(err, "key file already exists (refusing to overwrite)");
        return false;
    }
    RngCtx rng;
    if (!rng.ok) {
        set_err(err, "keygen RNG init failed");
        return false;
    }
    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    int rc = mbedtls_pk_setup(&pk, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY));
    if (rc == 0)
        rc = mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(pk),
                                 RngCtx::callback, &rng.ctr);
    unsigned char pem[4096] = {};
    if (rc == 0) rc = mbedtls_pk_write_key_pem(&pk, pem, sizeof(pem));
    const bool priv_ok =
        rc == 0 && write_text(private_path,
                              reinterpret_cast<const char*>(pem), true, err);
    std::memset(pem, 0, sizeof(pem));
    if (priv_ok && rc == 0)
        rc = mbedtls_pk_write_pubkey_pem(&pk, pem, sizeof(pem));
    const bool pub_ok =
        priv_ok && rc == 0 &&
        write_text(public_path, reinterpret_cast<const char*>(pem), false,
                   err);
    mbedtls_pk_free(&pk);
    if (!pub_ok) {
        if (!priv_ok) set_err(err, pk_error("anchor keygen failed", rc));
        std::filesystem::remove(private_path, ec);
        return false;
    }
    return true;
}

bool ComplianceAnchor::append(std::uint64_t event_count,
                              const std::string& chain_hash, Nanos ts_ns,
                              std::string* err) {
    if (path_.empty()) {
        set_err(err, "anchor disabled");
        return false;
    }
    if (!tail_ok_) {
        set_err(err, "anchor tail is corrupt");
        return false;
    }
    if (event_count <= last_count_) {
        set_err(err, "anchor event count not increasing");
        return false;
    }
    if (chain_hash.size() != 64 || !is_hex(chain_hash)) {
        set_err(err, "anchor chain hash is not sha256 hex");
        return false;
    }
    const std::string body = "1|" + std::to_string(event_count) + "|" +
                             chain_hash + "|" + std::to_string(ts_ns) + "|" +
                             last_hash_;
    std::string sig = "-";
    if (!private_key_path_.empty()) {
        if (!sign_body(private_key_path_, body, &sig, err)) return false;
    } else if (!public_key_path_.empty()) {
        set_err(err, "anchor signing key is not configured");
        return false;
    }
    const std::string line = "A|" + body + "|" + sig;

    std::error_code fs_ec;
    const auto parent = std::filesystem::path(path_).parent_path();
    if (!parent.empty())
        std::filesystem::create_directories(parent, fs_ec);
    if (fs_ec) {
        set_err(err, "cannot create anchor directory: " + fs_ec.message());
        return false;
    }
    const bool fresh = !std::filesystem::exists(path_);
    std::ofstream f(path_, std::ios::app);
    if (!f) {
        set_err(err, "cannot append anchor " + path_);
        return false;
    }
    if (fresh) f << "HFTANCHOR1\n";
    f << line << '\n';
    f.flush();
    if (!f) {
        set_err(err, "anchor write failed " + path_);
        return false;
    }
    last_count_ = event_count;
    last_hash_ = sha256_hex(line);
    ++checkpoints_;
    return true;
}

bool ComplianceAnchor::verify(const std::string& compliance_path,
                              std::string* err) {
    if (path_.empty()) {
        set_err(err, "anchor disabled");
        return false;
    }
    std::ifstream af(path_);
    if (!af) {
        set_err(err, "anchor file not found");
        return false;
    }

    mbedtls_pk_context pub;
    mbedtls_pk_init(&pub);
    const bool use_public = !public_key_path_.empty();
    const bool check_sig = use_public || !private_key_path_.empty();
    if (check_sig) {
        int rc = 7;
        if (use_public) {
            rc = mbedtls_pk_parse_public_keyfile(&pub, public_key_path_.c_str());
        } else {
            RngCtx rng;
            if (!rng.ok) {
                mbedtls_pk_free(&pub);
                set_err(err, "anchor verify RNG init failed");
                return false;
            }
            rc = mbedtls_pk_parse_keyfile(&pub, private_key_path_.c_str(),
                                          nullptr, RngCtx::callback, &rng.ctr);
        }
        if (rc != 0) {
            mbedtls_pk_free(&pub);
            set_err(err, pk_error("cannot load anchor verification key", rc));
            return false;
        }
    }

    struct Checkpoint {
        std::uint64_t count;
        std::string   chain;
    };
    std::vector<Checkpoint> cps;
    std::string line;
    std::string prev_record = "GENESIS_A";
    std::uint64_t prev_count = 0;
    std::size_t line_no = 0;
    while (std::getline(af, line)) {
        ++line_no;
        if (line.empty() || line == "HFTANCHOR1") continue;
        const auto fld = split_char(line, '|');
        std::uint64_t count = 0;
        std::uint64_t ts = 0;
        if (fld.size() != 7 || fld[0] != "A" || fld[1] != "1" ||
            !parse_u64(fld[2], &count) || count == 0 ||
            !parse_u64(fld[4], &ts) || fld[3].size() != 64 ||
            !is_hex(fld[3])) {
            mbedtls_pk_free(&pub);
            set_err(err, "malformed anchor line " + std::to_string(line_no));
            return false;
        }
        if (count <= prev_count) {
            mbedtls_pk_free(&pub);
            set_err(err, "anchor count not increasing at line " +
                            std::to_string(line_no));
            return false;
        }
        if (fld[5] != prev_record) {
            mbedtls_pk_free(&pub);
            set_err(err, "anchor prev-hash break at line " +
                            std::to_string(line_no));
            return false;
        }
        if (check_sig) {
            const std::string body = fld[1] + "|" + fld[2] + "|" + fld[3] +
                                     "|" + fld[4] + "|" + fld[5];
            if (!verify_body(pub, body, fld[6])) {
                mbedtls_pk_free(&pub);
                set_err(err, "anchor signature mismatch at line " +
                                std::to_string(line_no));
                return false;
            }
        } else if (fld[6] != "-") {
            mbedtls_pk_free(&pub);
            set_err(err, "anchor is signed but no public key was provided");
            return false;
        }
        prev_record = sha256_hex(line);
        prev_count = count;
        cps.push_back({count, fld[3]});
    }
    mbedtls_pk_free(&pub);
    if (cps.empty()) {
        set_err(err, "anchor file has no checkpoints");
        return false;
    }

    std::ifstream cf(compliance_path);
    if (!cf) {
        set_err(err, "compliance log not found");
        return false;
    }
    std::string chain_prev = "GENESIS";
    std::size_t events = 0;
    std::size_t ai = 0;
    while (std::getline(cf, line)) {
        if (line.empty() || line.rfind("ts_ns,", 0) == 0) continue;
        const auto fld = split_char(line, ',');
        if (fld.size() != 14) {
            set_err(err, "malformed compliance line");
            return false;
        }
        std::string row;
        for (std::size_t i = 0; i < 12; ++i) {
            if (i != 0) row += ',';
            row += fld[i];
        }
        if (fld[12] != chain_prev) {
            set_err(err, "compliance prev-hash break");
            return false;
        }
        const std::string h = sha256_hex(chain_prev + "|" + row);
        if (h != fld[13]) {
            set_err(err, "compliance hash mismatch");
            return false;
        }
        chain_prev = h;
        ++events;
        while (ai < cps.size() && cps[ai].count == events) {
            if (cps[ai].chain != h) {
                set_err(err, "checkpoint mismatch at event " +
                                std::to_string(events));
                return false;
            }
            ++ai;
        }
        if (ai < cps.size() && cps[ai].count < events) {
            set_err(err, "checkpoint " + std::to_string(cps[ai].count) +
                            " has no matching event");
            return false;
        }
    }
    if (ai != cps.size()) {
        set_err(err, "compliance log truncated at " +
                              std::to_string(events) + " events (checkpoint " +
                              std::to_string(cps[ai].count) + " missing)");
        return false;
    }
    last_count_ = prev_count;
    last_hash_ = prev_record;
    checkpoints_ = cps.size();
    tail_ok_ = true;
    return true;
}

bool ComplianceAnchor::head(const std::string& anchor_path,
                            std::uint64_t* count, std::string* chain_hash,
                            std::string* record_hash, std::string* err) {
    if (anchor_path.empty()) {
        set_err(err, "anchor disabled");
        return false;
    }
    std::ifstream f(anchor_path);
    if (!f) {
        set_err(err, "anchor file not found");
        return false;
    }
    std::string line;
    bool found = false;
    std::string prev_record = "GENESIS_A";
    std::uint64_t prev_count = 0;
    while (std::getline(f, line)) {
        if (line.empty() || line == "HFTANCHOR1") continue;
        const auto fld = split_char(line, '|');
        std::uint64_t c = 0;
        if (fld.size() != 7 || fld[0] != "A" || fld[1] != "1" ||
            !parse_u64(fld[2], &c) || c <= prev_count ||
            fld[3].size() != 64 || !is_hex(fld[3]) ||
            fld[5] != prev_record) {
            set_err(err, "malformed anchor record");
            return false;
        }
        if (count != nullptr) *count = c;
        if (chain_hash != nullptr) *chain_hash = fld[3];
        prev_record = sha256_hex(line);
        prev_count = c;
        if (record_hash != nullptr) *record_hash = prev_record;
        found = true;
    }
    if (!found) {
        set_err(err, "anchor file has no checkpoints");
        return false;
    }
    return true;
}

ComplianceAnchor::ComplianceAnchor(std::string path,
                                   std::string public_key_path,
                                   std::string private_key_path,
                                   std::size_t every)
    : path_(std::move(path)),
      public_key_path_(std::move(public_key_path)),
      private_key_path_(std::move(private_key_path)),
      every_(every > 0 ? every : 1) {
    if (!path_.empty()) load_tail(nullptr);
}

} // namespace hft
