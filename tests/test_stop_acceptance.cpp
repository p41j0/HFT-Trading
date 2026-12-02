// Windows-only acceptance for the desktop STOP command. The real engine is
// launched with an idle UDP config; this test opens the same v2 bridge,
// pushes UiCmdEngineShutdown, and requires a clean exit before the config's
// max_runtime_sec safety stop. It never sends a trading order.

#include "hft/ui_bridge.hpp"

#ifdef _WIN32
#include <windows.h>
#endif

#include <cstdio>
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

std::string read_all(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in),
                       std::istreambuf_iterator<char>());
}

bool contains(const std::string& text, const char* needle) {
    return text.find(needle) != std::string::npos;
}

int fail(const fs::path& temp, const std::string& why,
         const std::string& log) {
    std::printf("stop acceptance FAIL: %s\n", why.c_str());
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
        std::printf("stop acceptance FAIL: engine or config not found\n");
        return 2;
    }

    const DWORD pid = GetCurrentProcessId();
    const DWORD stamp = GetTickCount();
    const std::string ns = "stopacc_" + std::to_string(pid) + "_" +
                           std::to_string(stamp);
    if (!SetEnvironmentVariableA("HFT_UI_BRIDGE", ns.c_str())) {
        std::printf("stop acceptance FAIL: cannot set bridge namespace\n");
        return 1;
    }

    const fs::path temp =
        fs::temp_directory_path(ec) /
        ("hft_stop_acceptance_" + std::to_string(pid) + "_" +
         std::to_string(stamp));
    fs::create_directories(temp, ec);
    if (ec) {
        std::printf("stop acceptance FAIL: temp dir: %s\n",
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
        std::printf("stop acceptance FAIL: cannot create log\n");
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
        std::printf("stop acceptance FAIL: CreateProcess error %lu\n",
                    static_cast<unsigned long>(GetLastError()));
        fs::remove_all(temp, ec);
        return 1;
    }
    CloseHandle(pi.hThread);

    std::unique_ptr<hft::UiControls> controls;
    if (!wait_for_controls(ns, controls, 5000)) {
        TerminateProcess(pi.hProcess, 9);
        WaitForSingleObject(pi.hProcess, 2000);
        CloseHandle(pi.hProcess);
        return fail(temp, "v2 bridge mapping did not appear",
                    read_all(log_path));
    }
    controls->push_command(hft::UiCmdEngineShutdown);
    controls.reset();

    const DWORD wait = WaitForSingleObject(pi.hProcess, 10000);
    DWORD exit_code = 99;
    if (wait == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &exit_code);
    const DWORD elapsed = GetTickCount() - stamp;
    if (wait != WAIT_OBJECT_0) {
        TerminateProcess(pi.hProcess, 9);
        WaitForSingleObject(pi.hProcess, 2000);
    }
    CloseHandle(pi.hProcess);
    const std::string log_text = read_all(log_path);

    int result = 0;
    if (wait != WAIT_OBJECT_0) {
        result = fail(temp, "engine did not exit after STOP", log_text);
    } else if (exit_code != 0) {
        result = fail(temp, "engine exit code " +
                          std::to_string(exit_code), log_text);
    } else if (!contains(log_text, "STOP requested")) {
        result = fail(temp, "STOP log line missing", log_text);
    } else if (!contains(log_text, "entries blocked")) {
        result = fail(temp, "entries blocked log line missing", log_text);
    } else if (contains(log_text, "FATAL")) {
        result = fail(temp, "engine logged FATAL", log_text);
    } else if (elapsed >= 13500) {
        // chaos_replay.json uses max_runtime_sec=14. A clean STOP must land
        // before that safety stop; the log check above still proves the path.
        result = fail(temp, "STOP exit arrived after the natural runtime",
                      log_text);
    }

    std::error_code remove_ec;
    fs::remove_all(temp, remove_ec);
    if (result == 0) {
        std::printf("STOP ACCEPTANCE PASSED (exit 0, %lu ms)\n",
                    static_cast<unsigned long>(elapsed));
    }
    return result;
}

#else

int main() {
    std::printf("stop acceptance: Windows-only\n");
    return 0;
}

#endif
