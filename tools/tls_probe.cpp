// hft_tls_probe — S24/S25 acceptance harness: TLS 1.2 handshake + certificate
// validation against a live FIX endpoint, optionally followed by a FIX Logon
// to prove the encrypted transport carries a valid session.
//
//   hft_tls_probe <host> <port> [--logon] [--sender=<comp>] [--target=<comp>]
//                 [--username=<553>] [--env-password=<VAR_NAME>]
//
// The password is read from the named environment variable and is never
// printed; log frames redact 554/925 the same way the FIX log does.
// Exit codes: 0 = handshake (and logon reply, if requested) verified;
// 2 = usage; 3 = TCP/TLS failure; 4 = logon rejected or no reply.
#include "hft/fix_session.hpp"
#include "hft/tls_socket.hpp"

#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <thread>
#include <vector>

namespace {

std::string redact(std::string frame) {
    for (const char* tag : {"554=", "925="}) {
        std::size_t p = 0;
        while ((p = frame.find(tag, p)) != std::string::npos) {
            const std::size_t v = p + std::strlen(tag);
            std::size_t e = v;
            while (e < frame.size() && frame[e] != '\x01' &&
                   frame[e] != '\n')
                ++e;
            frame.replace(v, e - v, "***");
            p = v + 3;
        }
    }
    return frame;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr,
                     "usage: hft_tls_probe <host> <port> [--logon] "
                     "[--sender=<comp>] [--target=<comp>] "
                     "[--username=<553>] [--env-password=<VAR>]\n");
        return 2;
    }
    const std::string host = argv[1];
    const unsigned    port = static_cast<unsigned>(std::atoi(argv[2]));
    bool        logon      = false;
    std::string sender     = "PROBE";
    std::string target     = "cServer";
    std::string sub        = "QUOTE";
    std::string username;
    const char* env_pw_var = nullptr;
    for (int i = 3; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--logon") logon = true;
        else if (a.rfind("--sender=", 0) == 0) sender = a.substr(9);
        else if (a.rfind("--target=", 0) == 0) target = a.substr(9);
        else if (a.rfind("--sub=", 0) == 0) sub = a.substr(6);
        else if (a.rfind("--username=", 0) == 0) username = a.substr(11);
        else if (a.rfind("--env-password=", 0) == 0)
            env_pw_var = argv[i] + 15;
        else {
            std::fprintf(stderr, "unknown argument: %s\n", a.c_str());
            return 2;
        }
    }

    hft::TlsSocket tls;
    std::string    error;
    if (!tls.connect(host, static_cast<std::uint16_t>(port),
                     hft::TlsVersion::Tls12, &error)) {
        std::printf("TLS FAIL %s:%u (%s)\n", host.c_str(), port,
                    error.c_str());
        return 3;
    }
    std::printf("TLS OK %s:%u handshake complete, certificate validated\n",
                host.c_str(), port);
    if (!logon) return 0;

    // Logon: encode_frame() adds 8=/9=/10=; field order must match cServer
    // (35,34,49,50,52,56,57 then 98,108,141,553,554) or it rejects with
    // "Tag specified out of required order".
    char ts[32];
    {
        const std::time_t t = std::time(nullptr);
        std::tm g{};
#if defined(_WIN32)
        gmtime_s(&g, &t);
#else
        gmtime_r(&t, &g); // POSIX; gmtime_s is MSVC-only (arg order differs)
#endif
        std::snprintf(ts, sizeof(ts), "%04d%02d%02d-%02d:%02d:%02d",
                      g.tm_year + 1900, g.tm_mon + 1, g.tm_mday, g.tm_hour,
                      g.tm_min, g.tm_sec);
    }
    std::vector<std::string> f = {
        "35=A", "34=1", "49=" + sender, "50=" + sub,
        std::string("52=") + ts, "56=" + target, "57=" + sub,
        "98=0", "108=30", "141=Y"};
    if (!username.empty()) f.push_back("553=" + username);
    if (env_pw_var != nullptr) {
        const char* pw = std::getenv(env_pw_var);
        if (pw == nullptr || pw[0] == '\0') {
            std::printf("LOGON SKIP: env %s is not set\n", env_pw_var);
            return 4;
        }
        f.push_back("554=" + std::string(pw));
    }
    const std::string frame = hft::FixCodec::encode_frame("FIX.4.4", f);
    if (!tls.send_all(frame.data(), frame.size())) {
        std::printf("LOGON FAIL: send error after handshake\n");
        return 3;
    }
    std::printf("LOGON SENT (redacted): %s\n",
                redact(frame).substr(0, 220).c_str());

    hft::FixCodec codec;
    char          buf[4096];
    for (int attempt = 0; attempt < 40; ++attempt) { // ~4 s
        const int n = tls.recv(buf, sizeof(buf));
        if (n < 0) break;
        if (n > 0) {
            std::vector<std::string> frames;
            codec.extract_frames(buf, static_cast<std::size_t>(n), frames);
            for (const auto& fr : frames) {
                std::printf("RECV (redacted): %s\n",
                            redact(fr).substr(0, 220).c_str());
                if (fr.find("35=A") != std::string::npos) {
                    std::printf(
                        "LOGON OK: server accepted the TLS session\n");
                    return 0;
                }
                if (fr.find("35=3") != std::string::npos ||
                    fr.find("35=5") != std::string::npos) {
                    std::printf("LOGON FAIL: server rejected (Logout/Reject)\n");
                    return 4;
                }
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    std::printf("LOGON TIMEOUT: no reply within 4 s\n");
    return 4;
}
