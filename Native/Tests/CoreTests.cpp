#include <windows.h>
#include <iostream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include "../Core/Core.h"
#include "../Shared/Protocol.h"

namespace {

int g_failures = 0;

void Expect(bool condition, const char* expr, int line) {
    if (!condition) {
        std::cerr << "[FAIL] line " << line << ": " << expr << "\n";
        ++g_failures;
    }
}

#define EXPECT(expr) Expect((expr), #expr, __LINE__)

void TestProcessTreeCycleSafety() {
    using namespace energystar::core;

    // Normal tree: 10 -> {20, 30}, 20 -> {40}
    std::unordered_map<DWORD, std::vector<DWORD>> normalTree{
        { 10, { 20, 30 } },
        { 20, { 40 } }
    };
    auto desc = GetDescendants(10, normalTree);
    EXPECT(desc.size() == 3);

    // Direct self-cycle (e.g. PID 0 -> 0)
    std::unordered_map<DWORD, std::vector<DWORD>> selfCycle{
        { 0, { 0, 4 } },
        { 4, { 100 } }
    };
    auto selfDesc = GetDescendants(0, selfCycle);
    EXPECT(selfDesc.size() == 2);

    // 3-node PID reuse cycle: 100 -> 200 -> 300 -> 100
    std::unordered_map<DWORD, std::vector<DWORD>> pidCycle{
        { 100, { 200 } },
        { 200, { 300 } },
        { 300, { 100, 400 } }
    };
    auto cycleDesc = GetDescendants(100, pidCycle);
    EXPECT(cycleDesc.size() == 3);

    // Diamond graph: 1 -> {2, 3}, 2 -> {4}, 3 -> {4} (4 must appear once)
    std::unordered_map<DWORD, std::vector<DWORD>> diamond{
        { 1, { 2, 3 } },
        { 2, { 4 } },
        { 3, { 4 } }
    };
    auto diamondDesc = GetDescendants(1, diamond);
    EXPECT(diamondDesc.size() == 3);
}

void TestUtf8RoundTrip() {
    using namespace energystar::core;

    const std::wstring ascii = L"C:\\Program Files\\App\\app.exe";
    EXPECT(Utf8ToWide(WideToUtf8(ascii)) == ascii);

    // Non-ASCII Unicode characters in Windows user profile path
    const std::wstring unicodePath = L"C:\\Users\\\u09AA\u09B0\u09C0\u0995\u09CD\u09B7\u09BE\\AppData\\Local\\Caf\u00E9\\app.exe";
    const std::string utf8 = WideToUtf8(unicodePath);
    EXPECT(!utf8.empty());
    EXPECT(Utf8ToWide(utf8) == unicodePath);

    EXPECT(Utf8ToWide("").empty());
    EXPECT(WideToUtf8(L"").empty());
}

void TestConfigParsingAndFormatting() {
    using namespace energystar::core;

    PowerMode mode = PowerMode::Off;
    DWORD logging = 1;

    // Laptop with UTF-8 BOM and CRLF
    const std::string bomCrlf = "\xEF\xBB\xBFmode=auto\r\nlog=on\r\n";
    ParseConfigText(bomCrlf, true, mode, logging);
    EXPECT(mode == PowerMode::Automatic);
    EXPECT(logging == 1);

    // Desktop coerces Automatic -> AlwaysOn
    ParseConfigText(bomCrlf, false, mode, logging);
    EXPECT(mode == PowerMode::AlwaysOn);
    EXPECT(logging == 1);

    // Desktop allows Off
    ParseConfigText("mode=off\nlog=off\n", false, mode, logging);
    EXPECT(mode == PowerMode::Off);
    EXPECT(logging == 0);

    // Empty config defaults
    ParseConfigText("", true, mode, logging);
    EXPECT(mode == PowerMode::Automatic);
    EXPECT(logging == 0);

    ParseConfigText("", false, mode, logging);
    EXPECT(mode == PowerMode::AlwaysOn);
    EXPECT(logging == 0);

    // Formatting coerces Automatic -> AlwaysOn on desktop
    EXPECT(FormatConfigText(PowerMode::Automatic, 0, false) == "mode=always\nlog=off\n");
    EXPECT(FormatConfigText(PowerMode::Automatic, 1, true) == "mode=auto\nlog=on\n");
    EXPECT(FormatConfigText(PowerMode::Off, 0, true) == "mode=off\nlog=off\n");
}

void TestWhitelistParsingValidationAndDedup() {
    using namespace energystar::core;

    EXPECT(ValidateWhitelistPath(L"C:\\Tools\\build.exe"));
    EXPECT(ValidateWhitelistPath(L"d:\\Games\\Game.EXE"));
    EXPECT(ValidateWhitelistPath(L"\\\\server\\share\\app.exe"));
    EXPECT(!ValidateWhitelistPath(L""));
    EXPECT(!ValidateWhitelistPath(L"relative\\app.exe"));
    EXPECT(!ValidateWhitelistPath(L"C:\\Tools\\shortcut.lnk"));
    EXPECT(!ValidateWhitelistPath(L"C:\\Tools\\noext"));

    std::wstring tooLong(kPathChars, L'a');
    tooLong[0] = L'C';
    tooLong[1] = L':';
    tooLong[2] = L'\\';
    tooLong.replace(tooLong.size() - 4, 4, L".exe");
    EXPECT(!ValidateWhitelistPath(tooLong.c_str()));

    std::vector<std::wstring> list{ L"C:\\Tools\\App.exe" };
    EXPECT(HasDuplicatePathIgnoreCase(list, L"c:\\tools\\app.EXE"));
    EXPECT(!HasDuplicatePathIgnoreCase(list, L"C:\\Tools\\Other.exe"));

    // Parse with BOM, CRLF, Unicode path, invalid entries, and case-insensitive duplicate
    const std::wstring unicodeExe = L"C:\\Users\\\u09AA\u09B0\u09C0\u0995\u09CD\u09B7\u09BE\\tool.exe";
    std::string raw = "\xEF\xBB\xBF";
    raw += "C:\\Tools\\App.exe\r\n";
    raw += "c:\\tools\\app.EXE\r\n";
    raw += "C:\\Tools\\bad.lnk\r\n";
    raw += "   \r\n";
    raw += WideToUtf8(unicodeExe) + "\n";

    auto parsed = ParseWhitelistText(raw);
    EXPECT(parsed.size() == 2);
    EXPECT(parsed[0] == L"C:\\Tools\\App.exe");
    EXPECT(parsed[1] == unicodeExe);

    // Round-trip format
    auto reparsed = ParseWhitelistText(FormatWhitelistText(parsed));
    EXPECT(reparsed == parsed);
}

void TestBypassAndPriorityPolicies() {
    using namespace energystar::core;

    // Audio & input helpers must be bypassed to avoid crackling and input lag
    EXPECT(IsBypassProcessName(L"audiodg.exe"));
    EXPECT(IsBypassProcessName(L"AUDIODG.EXE"));
    EXPECT(IsBypassProcessName(L"TextInputHost.exe"));
    EXPECT(IsBypassProcessName(L"Nahimic3.exe"));
    EXPECT(IsBypassProcessName(L"RtkAudUService64.exe"));
    EXPECT(IsBypassProcessName(L"explorer.exe"));
    EXPECT(IsBypassProcessName(L"EnergyStar.exe"));
    EXPECT(!IsBypassProcessName(L"notepad.exe"));

    // Safe background helpers get BELOW_NORMAL
    EXPECT(PreferBelowNormalPriorityName(L"RuntimeBroker.exe"));
    EXPECT(PreferBelowNormalPriorityName(L"taskhostw.exe"));
    EXPECT(!PreferBelowNormalPriorityName(L"audiodg.exe"));
    EXPECT(!PreferBelowNormalPriorityName(L"notepad.exe"));

    // User whitelist + bypass combined
    std::vector<std::wstring> exclusions{ L"C:\\Dev\\compiler.exe" };
    EXPECT(IsPathExcluded(L"c:\\dev\\COMPILER.EXE", exclusions));
    EXPECT(IsPathExcluded(L"C:\\Windows\\System32\\audiodg.exe", exclusions));
    EXPECT(!IsPathExcluded(L"C:\\Windows\\System32\\notepad.exe", exclusions));
}

void TestComputeBoostPriority() {
    using namespace energystar::core;

    // Managed HIGH_PRIORITY_CLASS process must be restored to HIGH, not downgraded to NORMAL
    EXPECT(ComputeBoostPriority(IDLE_PRIORITY_CLASS, true, HIGH_PRIORITY_CLASS) == HIGH_PRIORITY_CLASS);
    EXPECT(ComputeBoostPriority(IDLE_PRIORITY_CLASS, true, ABOVE_NORMAL_PRIORITY_CLASS) == ABOVE_NORMAL_PRIORITY_CLASS);

    // Managed NORMAL process restores to NORMAL
    EXPECT(ComputeBoostPriority(IDLE_PRIORITY_CLASS, true, NORMAL_PRIORITY_CLASS) == NORMAL_PRIORITY_CLASS);

    // Managed process whose original was IDLE/BELOW_NORMAL promotes to NORMAL on foreground boost
    EXPECT(ComputeBoostPriority(IDLE_PRIORITY_CLASS, true, BELOW_NORMAL_PRIORITY_CLASS) == NORMAL_PRIORITY_CLASS);

    // Unmanaged process must NOT have its priority forcibly changed (returns 0)
    EXPECT(ComputeBoostPriority(BELOW_NORMAL_PRIORITY_CLASS, false, 0) == 0);
    EXPECT(ComputeBoostPriority(IDLE_PRIORITY_CLASS, false, 0) == 0);
}

void TestDebounceAndLogRotation() {
    using namespace energystar::core;

    ULONGLONG last = 0;
    EXPECT(ShouldProcessDebouncedEvent(1000, last, 500));
    EXPECT(last == 1000);
    EXPECT(!ShouldProcessDebouncedEvent(1200, last, 500));
    EXPECT(!ShouldProcessDebouncedEvent(1499, last, 500));
    EXPECT(ShouldProcessDebouncedEvent(1500, last, 500));
    EXPECT(last == 1500);

    EXPECT(!ShouldRotateLog(1024, kDefaultLogMaxBytes));
    EXPECT(!ShouldRotateLog(kDefaultLogMaxBytes - 1, kDefaultLogMaxBytes));
    EXPECT(ShouldRotateLog(kDefaultLogMaxBytes, kDefaultLogMaxBytes));
    EXPECT(ShouldRotateLog(kDefaultLogMaxBytes + 100, kDefaultLogMaxBytes));
}

void TestProtocolLayout() {
    PipeMessage msg{};
    EXPECT(msg.magic == kProtocolMagic);
    EXPECT(kHeaderSize > 0);
    EXPECT(kHeaderSize < sizeof(PipeMessage));
}

void TestOverlappedPipeConfigureAndStatusRoundTrip() {
    using namespace energystar::core;

    const std::wstring pipeName = L"\\\\.\\pipe\\EnergyStar.UnitTest." + std::to_wstring(GetCurrentProcessId());
    HANDLE stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE serverReady = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    EXPECT(stopEvent != nullptr);
    EXPECT(serverReady != nullptr);

    bool serverConfigureOk = false;
    bool serverStatusOk = false;

    std::thread server([&]() {
        HANDLE ioEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        for (int i = 0; i < 2; ++i) {
            HANDLE pipe = CreateNamedPipeW(pipeName.c_str(),
                PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                PIPE_UNLIMITED_INSTANCES, sizeof(PipeMessage), sizeof(PipeMessage), 1000, nullptr);
            if (pipe == INVALID_HANDLE_VALUE) break;
            if (i == 0) SetEvent(serverReady);

            OVERLAPPED ov{};
            ov.hEvent = ioEvent;
            ResetEvent(ioEvent);
            BOOL connected = ConnectNamedPipe(pipe, &ov);
            if (!connected) {
                const DWORD err = GetLastError();
                if (err == ERROR_PIPE_CONNECTED) connected = TRUE;
                else if (err == ERROR_IO_PENDING) {
                    HANDLE waits[2] = { stopEvent, ioEvent };
                    if (WaitForMultipleObjects(2, waits, FALSE, 5000) == WAIT_OBJECT_0 + 1) {
                        DWORD transferred = 0;
                        connected = GetOverlappedResult(pipe, &ov, &transferred, FALSE);
                    }
                }
            }
            if (connected) {
                PipeMessage req{}, resp{};
                DWORD bytes = 0;
                if (PipeReadMessage(pipe, &req, sizeof(req), stopEvent, ioEvent, 2000, bytes) &&
                    bytes >= kHeaderSize && req.magic == kProtocolMagic) {
                    if (req.action == PipeAction::Configure && bytes == sizeof(req) &&
                        req.mode == PowerMode::AlwaysOn && req.exclusionCount == 1 &&
                        _wcsicmp(req.exclusions[0], L"C:\\Tools\\test.exe") == 0) {
                        serverConfigureOk = true;
                    } else if (req.action == PipeAction::Status && bytes == kHeaderSize) {
                        serverStatusOk = true;
                    }
                    resp = req;
                    resp.foregroundPid = 1;
                    PipeWriteMessage(pipe, &resp, sizeof(resp), stopEvent, ioEvent, 2000);
                }
                FlushFileBuffers(pipe);
                DisconnectNamedPipe(pipe);
            }
            CloseHandle(pipe);
        }
        if (ioEvent) CloseHandle(ioEvent);
    });

    EXPECT(WaitForSingleObject(serverReady, 3000) == WAIT_OBJECT_0);

    // 1. Send full PipeAction::Configure message (the exact payload sent by UI SaveSettings)
    {
        HANDLE client = CreateFileW(pipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        EXPECT(client != INVALID_HANDLE_VALUE);
        if (client != INVALID_HANDLE_VALUE) {
            PipeMessage msg{};
            msg.action = PipeAction::Configure;
            msg.mode = PowerMode::AlwaysOn;
            msg.logging = 1;
            msg.exclusionCount = 1;
            wcscpy_s(msg.exclusions[0], L"C:\\Tools\\test.exe");
            DWORD written = 0, read = 0;
            EXPECT(WriteFile(client, &msg, sizeof(msg), &written, nullptr) && written == sizeof(msg));
            EXPECT(ReadFile(client, &msg, sizeof(msg), &read, nullptr) && read == sizeof(msg));
            EXPECT(msg.magic == kProtocolMagic && msg.foregroundPid == 1);
            CloseHandle(client);
        }
    }

    // 2. Send header-only PipeAction::Status message
    {
        HANDLE client = INVALID_HANDLE_VALUE;
        for (int attempt = 0; attempt < 10; ++attempt) {
            client = CreateFileW(pipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            if (client != INVALID_HANDLE_VALUE) break;
            Sleep(20);
        }
        EXPECT(client != INVALID_HANDLE_VALUE);
        if (client != INVALID_HANDLE_VALUE) {
            PipeMessage msg{};
            msg.action = PipeAction::Status;
            DWORD written = 0, read = 0;
            EXPECT(WriteFile(client, &msg, kHeaderSize, &written, nullptr) && written == kHeaderSize);
            EXPECT(ReadFile(client, &msg, sizeof(msg), &read, nullptr) && read == sizeof(msg));
            EXPECT(msg.magic == kProtocolMagic && msg.foregroundPid == 1);
            CloseHandle(client);
        }
    }

    server.join();
    EXPECT(serverConfigureOk);
    EXPECT(serverStatusOk);

    CloseHandle(serverReady);
    CloseHandle(stopEvent);
}

} // namespace

int main() {
    TestProcessTreeCycleSafety();
    TestUtf8RoundTrip();
    TestConfigParsingAndFormatting();
    TestWhitelistParsingValidationAndDedup();
    TestBypassAndPriorityPolicies();
    TestComputeBoostPriority();
    TestDebounceAndLogRotation();
    TestProtocolLayout();
    TestOverlappedPipeConfigureAndStatusRoundTrip();

    if (g_failures == 0) {
        std::cout << "All EnergyStarCore unit tests passed.\n";
        return 0;
    }
    std::cerr << g_failures << " unit test assertion(s) failed.\n";
    return 1;
}
