#include "hft/tick_writer.hpp"

#include <chrono>
#include <ctime>
#include <cstring>

#ifdef _WIN32
#include <direct.h>
#else
#include <sys/stat.h>
#endif

namespace hft {

namespace {
void ensure_dir(const std::string& dir) {
    if (dir.empty()) return;
#ifdef _WIN32
    _mkdir(dir.c_str()); // no-op when it already exists
#else
    mkdir(dir.c_str(), 0755);
#endif
}

std::string session_file_name(const std::string& dir, const std::string& name) {
    char stamp[32];
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    std::snprintf(stamp, sizeof(stamp), "%04d%02d%02d_%02d%02d%02d",
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                  tm.tm_hour, tm.tm_min, tm.tm_sec);
    std::string file = dir + "/" +
                       (name.empty() ? std::string("ticks_") + stamp : name);
    file += ".tfx";
    return file;
}
} // namespace

TickWriter::TickWriter(const std::string& dir, const std::string& name,
                       bool encrypt, const std::string& key_path) {
    ensure_dir(dir);
    path_ = session_file_name(dir, name);
    file_ = std::fopen(path_.c_str(), "wb");
    if (!file_) return;
    std::setvbuf(file_, nullptr, _IOFBF, 1024 * 1024); // 1 MiB stdio buffer

    const std::uint32_t version = encrypt ? 2 : 1;
    const Nanos start = now_ns();
    if (encrypt) {
        if (!load_or_create_tick_key(key_path, key_)) {
            std::printf("tick log: encryption key unavailable (%s)\n",
                        key_path.c_str());
            std::fclose(file_);
            file_ = nullptr;
            return;
        }
        encrypt_ = true;
        random_bytes(iv_, sizeof(iv_));
        std::fwrite("TFWE", 1, 4, file_);
        std::fwrite(&version, sizeof(version), 1, file_);
        std::fwrite(&start, sizeof(start), 1, file_);
        std::fwrite(iv_, 1, sizeof(iv_), file_);
    } else {
        std::fwrite("TFW1", 1, 4, file_);
        std::fwrite(&version, sizeof(version), 1, file_);
        std::fwrite(&start, sizeof(start), 1, file_);
    }
}

TickWriter::~TickWriter() {
    if (file_) {
        std::fflush(file_);
        std::fclose(file_);
    }
}

void TickWriter::write(const TickData& t) {
    if (!file_) return;
    TickRecord r{};
    r.receive_ns  = static_cast<std::uint64_t>(t.receive_ts_ns);
    r.exchange_ns = static_cast<std::uint64_t>(t.exchange_ts_ns);
    r.venue_id    = t.venue_id;
    std::memcpy(r.symbol, t.symbol, sizeof(r.symbol));
    r.bid      = t.bid;
    r.ask      = t.ask;
    r.bid_size = t.bid_size;
    r.ask_size = t.ask_size;
    if (encrypt_) {
        std::uint8_t sealed[kTickSealedSize] = {};
        if (!seal_tick_record(key_, iv_, seq_, &r, sealed)) return;
        std::fwrite(sealed, 1, sizeof(sealed), file_);
        ++seq_;
    } else {
        std::fwrite(&r, sizeof(r), 1, file_);
    }
    ++written_;
    if (++since_flush_ >= 1000) { // crash-safety flush cadence
        std::fflush(file_);
        since_flush_ = 0;
    }
}

void TickWriter::flush() {
    if (file_) std::fflush(file_);
}

} // namespace hft
