// Windows-only acceptance for the TwoLeg group START/STOP lifecycle. The real
// engine is launched with a twoleg config (two executors, no terminals needed);
// this test opens the v2 command ring, pushes ONE command addressing leg A, and
// requires BOTH legs to change state in the additive v3 instance blob. It never
// sends a trading order.

#include "hft/ui_bridge.hpp"
#include "hft/ui_bridge_v3.hpp"

#ifdef _WIN32
#include <windows.h>
#endif

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

#ifdef _WIN32
namespace {

namespace fs = std::filesystem;

bool wait_for_controls(const std::string& ns,
                       std::unique_ptr<hft::UiControls>& out,
                       DWORD timeout_ms) {
    const DWORD start = GetTickCount();
    while (GetTickCount() - start < timeout_ms) {
        auto controls = std::make_unique<hft::UiControls>(ns.c_str());
        if (controls->valid()) {
            out = std::move(controls);
            return true;
        }
        Sleep(50);
    }
    return false;
}

// The v2 control mapping is created by whichever process attaches first; the
// engine's publisher rewinds its read cursor on attach. Wait for the v3 blob
// instead: it only exists once the engine is up, so a command pushed after it
// cannot be skipped as pre-attach backlog.
bool wait_for_instances(const std::string& ns,
                        std::unique_ptr<hft::UiInstanceReaderV3>& out,
                        DWORD timeout_ms) {
    const DWORD start = GetTickCount();
    while (GetTickCount() - start < timeout_ms) {
        auto reader = std::make_unique<hft::UiInstanceReaderV3>(ns.c_str());
        if (reader->valid()) {
            hft::UiInstanceBlobV3 blob{};
            if (reader->read_latest(blob) && blob.instance_count >= 2) {
                out = std::move(reader);
                return true;
            }
        }
        Sleep(50);
    }
    return false;
}

std::string read_all(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in),
                       std::istreambuf_iterator<char>());
}

bool contains(const std::string& text, const char* needle) {
    return text.find(needle) != std::string::npos;
}

int instance_state(const hft::UiInstanceReaderV3& reader, const char* name) {
    hft::UiInstanceBlobV3 blob{};
    if (!reader.read_latest(blob)) return -1;
    for (int i = 0; i < blob.instance_count; ++i) {
        if (std::strcmp(blob.instances[i].name, name) == 0)
            return blob.instances[i].state;
    }
    return -1;
}

// Poll until both legs sit in the requested state. Returns elapsed ms, or -1.
long wait_both(const hft::UiInstanceReaderV3& reader, std::int32_t want,
               DWORD timeout_ms) {
    const DWORD start = GetTickCount();
    while (GetTickCount() - start < timeout_ms) {
        const int a = instance_state(reader, "XAUUSD/A");
        const int b = instance_state(reader, "XAUUSD/B");
        if (a == want && b == want)
            return static_cast<long>(GetTickCount() - start);
        Sleep(25);
    }
    return -1;
}

int fail(const fs::path& temp, const std::string& why,
         const std::string& log) {
    std::printf("pair start acceptance FAIL: %s\n", why.c_str());
    if (!log.empty()) std::printf("--- engine log ---\n%s\n", log.c_str());
    std::error_code ec;
    fs::remove_all(temp, ec);
    return 1;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::printf("usage: %s <hft_mvp.exe> <config.json>\n", argv[0]);
        return 2;
    }
    const fs::path engine = fs::absolute(argv[1]);
    const fs::path config = fs::absolute(argv[2]);
    std::error_code ec;
    if (!fs::is_regular_file(engine, ec) ||
        !fs::is_regular_file(config, ec)) {
        std::printf("pair start acceptance FAIL: engine or config not found\n");
        return 2;
    }

    const DWORD pid = GetCurrentProcessId();
    const DWORD stamp = GetTickCount();
    const std::string ns = "pairacc_" + std::to_string(pid) + "_" +
                           std::to_string(stamp);
    if (!SetEnvironmentVariableA("HFT_UI_BRIDGE", ns.c_str())) {
        std::printf("pair start acceptance FAIL: cannot set bridge namespace\n");
        return 1;
    }

    const fs::path temp =
        fs::temp_directory_path(ec) /
        ("hft_pair_acceptance_" + std::to_string(pid) + "_" +
         std::to_string(stamp));
    fs::create_directories(temp, ec);
    if (ec) {
        std::printf("pair start acceptance FAIL: temp dir: %s\n",
                    ec.message().c_str());
        return 1;
    }
    const fs::path log_path = temp / "engine.log";

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE log = CreateFileW(log_path.wstring().c_str(), GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (log == INVALID_HANDLE_VALUE) {
        std::printf("pair start acceptance FAIL: cannot create log\n");
        fs::remove_all(temp, ec);
        return 1;
    }
    HANDLE nul = CreateFileA("NUL", GENERIC_READ,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul != INVALID_HANDLE_VALUE
                       ? nul
                       : GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = log;
    si.hStdError = log;
    PROCESS_INFORMATION pi{};
    std::string command =
        "\"" + engine.string() + "\" \"" + config.string() + "\"";
    std::vector<char> mutable_command(command.begin(), command.end());
    mutable_command.push_back('\0');
    const BOOL created = CreateProcessA(
        nullptr, mutable_command.data(), nullptr, nullptr, TRUE,
        CREATE_NO_WINDOW, nullptr, temp.string().c_str(), &si, &pi);
    CloseHandle(log);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!created) {
        std::printf("pair start acceptance FAIL: CreateProcess error %lu\n",
                    static_cast<unsigned long>(GetLastError()));
        fs::remove_all(temp, ec);
        return 1;
    }
    CloseHandle(pi.hThread);

    std::unique_ptr<hft::UiInstanceReaderV3> reader;
    if (!wait_for_instances(ns, reader, 10000)) {
        TerminateProcess(pi.hProcess, 9);
        WaitForSingleObject(pi.hProcess, 2000);
        CloseHandle(pi.hProcess);
        return fail(temp, "v3 instance blob did not publish 2 tabs",
                    read_all(log_path));
    }
    std::unique_ptr<hft::UiControls> controls;
    if (!wait_for_controls(ns, controls, 3000)) {
        TerminateProcess(pi.hProcess, 9);
        WaitForSingleObject(pi.hProcess, 2000);
        CloseHandle(pi.hProcess);
        return fail(temp, "v2 bridge mapping did not appear",
                    read_all(log_path));
    }

    int result = 0;
    const long running_ms = wait_both(*reader, hft::UiInstanceStateRunningV3,
                                      5000);
    if (running_ms < 0) {
        result = fail(temp, "legs did not boot Running",
                      read_all(log_path));
    }

    // One STOP addressed to leg A must stop both legs of the pair.
    if (result == 0) {
        controls->push_command(hft::UiCmdStrategyStop, "XAUUSD/A");
        if (wait_both(*reader, hft::UiInstanceStateStoppedV3, 5000) < 0) {
            result = fail(temp, "one STOP did not stop both legs",
                          read_all(log_path));
        }
    }
    // One START addressed to leg A must start both legs again. This is the
    // user-visible contract: TwoLeg acts like the OneLeg group button.
    if (result == 0) {
        controls->push_command(hft::UiCmdStrategyStart, "XAUUSD/A");
        if (wait_both(*reader, hft::UiInstanceStateRunningV3, 5000) < 0) {
            result = fail(temp, "one START did not start both legs",
                          read_all(log_path));
        }
    }
    controls->push_command(hft::UiCmdEngineShutdown);
    controls.reset();

    const DWORD wait = WaitForSingleObject(pi.hProcess, 10000);
    DWORD exit_code = 99;
    if (wait == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &exit_code);
    if (wait != WAIT_OBJECT_0) {
        TerminateProcess(pi.hProcess, 9);
        WaitForSingleObject(pi.hProcess, 2000);
    }
    CloseHandle(pi.hProcess);
    const std::string log_text = read_all(log_path);

    if (result == 0) {
        if (wait != WAIT_OBJECT_0) {
            result = fail(temp, "engine did not exit after shutdown",
                          log_text);
        } else if (exit_code != 0) {
            result = fail(temp, "engine exit code " +
                              std::to_string(exit_code), log_text);
        } else if (!contains(log_text,
                             "UI    STOP XAUUSD/A (pair, 2 legs")) {
            result = fail(temp, "pair STOP log line missing", log_text);
        } else if (!contains(log_text,
                             "UI    START XAUUSD/A (pair, 2 legs)")) {
            result = fail(temp, "pair START log line missing", log_text);
        } else if (contains(log_text, "is stopped")) {
            result = fail(temp, "pair leg rejected as stopped", log_text);
        } else if (contains(log_text, "FATAL")) {
            result = fail(temp, "engine logged FATAL", log_text);
        }
    }

    reader.reset();
    std::error_code remove_ec;
    fs::remove_all(temp, remove_ec);
    if (result == 0) {
        std::printf("PAIR START ACCEPTANCE PASSED (both legs follow one "
                    "command)\n");
    }
    return result;
}

#else

int main() {
    std::printf("pair start acceptance: Windows-only\n");
    return 0;
}

#endif
