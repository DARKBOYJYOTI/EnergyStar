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
    DWORD startupGrace = 0;
    DWORD throttleDelay = 0;

    // Laptop with UTF-8 BOM, CRLF, and custom timings
    const std::string bomCrlf = "\xEF\xBB\xBFmode=auto\r\nlog=on\r\nstartup_grace=12\r\nthrottle_delay=15\r\n";
    ParseConfigText(bomCrlf, true, mode, logging, startupGrace, throttleDelay);
    EXPECT(mode == PowerMode::Automatic);
    EXPECT(logging == 1);
    EXPECT(startupGrace == 12);
    EXPECT(throttleDelay == 15);

    // Desktop coerces Automatic -> AlwaysOn and clamps timings > kMaxTimingSec
    ParseConfigText("mode=auto\nlog=on\nstartup_grace=999\nthrottle_delay=0\n", false, mode, logging, startupGrace, throttleDelay);
    EXPECT(mode == PowerMode::AlwaysOn);
    EXPECT(logging == 1);
    EXPECT(startupGrace == kMaxTimingSec);
    EXPECT(throttleDelay == 0);

    // Desktop allows Off and preserves defaults (7 sec) when timing keys are absent (legacy config)
    ParseConfigText("mode=off\nlog=off\n", false, mode, logging, startupGrace, throttleDelay);
    EXPECT(mode == PowerMode::Off);
    EXPECT(logging == 0);
    EXPECT(startupGrace == kDefaultStartupGraceSec);
    EXPECT(throttleDelay == kDefaultThrottleDelaySec);

    // Empty config defaults
    ParseConfigText("", true, mode, logging, startupGrace, throttleDelay);
    EXPECT(mode == PowerMode::Automatic);
    EXPECT(logging == 0);
    EXPECT(startupGrace == 7);
    EXPECT(throttleDelay == 7);

    ParseConfigText("", false, mode, logging, startupGrace, throttleDelay);
    EXPECT(mode == PowerMode::AlwaysOn);
    EXPECT(logging == 0);
    EXPECT(startupGrace == 7);
    EXPECT(throttleDelay == 7);

    // Formatting coerces Automatic -> AlwaysOn on desktop and clamps timing values
    EXPECT(FormatConfigText(PowerMode::Automatic, 0, false, 7, 7) == "mode=always\nlog=off\nstartup_grace=7\nthrottle_delay=7\n");
    EXPECT(FormatConfigText(PowerMode::Automatic, 1, true, 0, 99) == "mode=auto\nlog=on\nstartup_grace=0\nthrottle_delay=60\n");
    EXPECT(FormatConfigText(PowerMode::Off, 0, true, 10, 5) == "mode=off\nlog=off\nstartup_grace=10\nthrottle_delay=5\n");

    // Experimental config defaults to off for legacy configs and round-trips cleanly
    ExperimentalConfig exp{};
    ParseConfigText("mode=auto\nlog=on\n", true, mode, logging, startupGrace, throttleDelay, &exp);
    EXPECT(!exp.timerCoalescing && !exp.memoryPriority && !exp.audioProtection);

    exp.timerCoalescing = true;
    exp.memoryPriority = false;
    exp.audioProtection = true;
    const std::string expText = FormatConfigText(PowerMode::Automatic, 1, true, 7, 7, &exp);
    ExperimentalConfig expParsed{};
    ParseConfigText(expText, true, mode, logging, startupGrace, throttleDelay, &expParsed);
    EXPECT(expParsed.timerCoalescing && !expParsed.memoryPriority && expParsed.audioProtection);
}

void TestStartupGraceAndBackgroundDelay() {
    using namespace energystar::core;

    constexpr ULONGLONG kOneSec100ns = 10000000ULL;
    const ULONGLONG created = 1000ULL * kOneSec100ns;

    // 0 sec grace = never in grace
    EXPECT(!IsWithinStartupGrace(created, created, 0));
    EXPECT(!IsWithinStartupGrace(created, created + kOneSec100ns, 0));

    // 7 sec startup grace
    EXPECT(IsWithinStartupGrace(created, created, 7));
    EXPECT(IsWithinStartupGrace(created, created + 6ULL * kOneSec100ns, 7));
    EXPECT(IsWithinStartupGrace(created, created + 7ULL * kOneSec100ns - 1, 7));
    EXPECT(!IsWithinStartupGrace(created, created + 7ULL * kOneSec100ns, 7));
    EXPECT(!IsWithinStartupGrace(created, created + 15ULL * kOneSec100ns, 7));

    // Clock skew (now < created) safely stays in grace
    EXPECT(IsWithinStartupGrace(created, created - kOneSec100ns, 7));

    // Background throttle delay (ms)
    EXPECT(IsBackgroundDelayElapsed(5000, 5000, 0));
    EXPECT(IsBackgroundDelayElapsed(0, 5000, 7));
    EXPECT(!IsBackgroundDelayElapsed(5000, 5000, 7));
    EXPECT(!IsBackgroundDelayElapsed(5000, 11999, 7));
    EXPECT(IsBackgroundDelayElapsed(5000, 12000, 7));
    EXPECT(IsBackgroundDelayElapsed(5000, 20000, 7));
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
    EXPECT(IsBypassProcessName(L"explorer.exe"));
    EXPECT(IsBypassProcessName(L"EnergyStar.exe"));
    EXPECT(!IsBypassProcessName(L"Nahimic3.exe"));
    EXPECT(!IsBypassProcessName(L"RtkAudUService64.exe"));
    EXPECT(!IsBypassProcessName(L"ChsIME.exe"));
    EXPECT(!IsBypassProcessName(L"WebViewHost.exe"));
    EXPECT(!IsBypassProcessName(L"SearchHost.exe"));
    EXPECT(!IsBypassProcessName(L"taskmgr.exe"));
    EXPECT(!IsBypassProcessName(L"StartMenuExperienceHost.exe"));
    EXPECT(!IsBypassProcessName(L"LockApp.exe"));
    EXPECT(!IsBypassProcessName(L"TabTip.exe"));
    EXPECT(!IsBypassProcessName(L"EnergyStar.Service.exe"));
    EXPECT(!IsBypassProcessName(L"EnergyStar.Agent.exe"));
    EXPECT(!IsBypassProcessName(L"msedge.exe"));
    EXPECT(!IsBypassProcessName(L"firefox.exe"));
    EXPECT(!IsBypassProcessName(L"Widgets.exe"));
    EXPECT(!IsBypassProcessName(L"procmon.exe"));
    EXPECT(!IsBypassProcessName(L"notepad.exe"));

    // Safe background helpers get BELOW_NORMAL
    EXPECT(PreferBelowNormalPriorityName(L"RuntimeBroker.exe"));
    EXPECT(PreferBelowNormalPriorityName(L"taskhostw.exe"));
    EXPECT(PreferBelowNormalPriorityName(L"StartMenuExperienceHost.exe"));
    EXPECT(PreferBelowNormalPriorityName(L"ShellExperienceHost.exe"));
    EXPECT(PreferBelowNormalPriorityName(L"ApplicationFrameHost.exe"));
    EXPECT(PreferBelowNormalPriorityName(L"LockApp.exe"));
    EXPECT(PreferBelowNormalPriorityName(L"TabTip.exe"));
    EXPECT(!PreferBelowNormalPriorityName(L"audiodg.exe"));
    EXPECT(!PreferBelowNormalPriorityName(L"notepad.exe"));

    // Shell/launcher hosts must not expand descendants when focused (e.g. clicking Desktop/Taskbar)
    EXPECT(!ShouldExpandForegroundDescendants(L"explorer.exe"));
    EXPECT(!ShouldExpandForegroundDescendants(L"EXPLORER.EXE"));
    EXPECT(!ShouldExpandForegroundDescendants(L"StartMenuExperienceHost.exe"));
    EXPECT(!ShouldExpandForegroundDescendants(L"SearchHost.exe"));
    EXPECT(!ShouldExpandForegroundDescendants(L"RuntimeBroker.exe"));
    EXPECT(!ShouldExpandForegroundDescendants(L"svchost.exe"));
    EXPECT(!ShouldExpandForegroundDescendants(L"taskmgr.exe"));
    EXPECT(!ShouldExpandForegroundDescendants(L""));
    EXPECT(!ShouldExpandForegroundDescendants(nullptr));
    // Normal apps and terminals should expand their child processes when focused
    EXPECT(ShouldExpandForegroundDescendants(L"chrome.exe"));
    EXPECT(ShouldExpandForegroundDescendants(L"Code.exe"));
    EXPECT(ShouldExpandForegroundDescendants(L"WindowsTerminal.exe"));
    EXPECT(ShouldExpandForegroundDescendants(L"notepad.exe"));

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
                        req.startupGraceSec == 12 && req.throttleDelaySec == 9 &&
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
            msg.startupGraceSec = 12;
            msg.throttleDelaySec = 9;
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

void TestDynamicServiceSpikeAlgorithm() {
    using namespace energystar::core;

    // Path-based Windows OS protection (case-insensitive, directory-boundary safe)
    EXPECT(IsWindowsSystemPath(L"C:\\Windows\\System32\\svchost.exe", L"C:\\Windows"));
    EXPECT(IsWindowsSystemPath(L"c:\\windows\\System32\\spoolsv.exe", L"C:\\Windows\\"));
    EXPECT(!IsWindowsSystemPath(L"C:\\WindowsApp\\Updater.exe", L"C:\\Windows"));
    EXPECT(!IsWindowsSystemPath(L"C:\\Program Files\\Vendor\\UpdaterService.exe", L"C:\\Windows"));
    EXPECT(!IsWindowsSystemPath(L"", L"C:\\Windows"));
    EXPECT(!IsWindowsSystemPath(nullptr, L"C:\\Windows"));

    // Multi-core CPU % calculation (16 logical CPUs, 5s interval, 1 full core pegged)
    constexpr ULONGLONG kFiveSec = 50000000ULL;
    auto m1 = ComputeProcessCpuMetrics(1000, 1000 + kFiveSec, 5000, 5000 + kFiveSec, 16);
    EXPECT(m1.valid);
    EXPECT(m1.corePercent >= 99.9 && m1.corePercent <= 100.1);
    EXPECT(m1.systemPercent >= 6.2 && m1.systemPercent <= 6.3);

    // Invalid intervals (< 1s, 0 CPUs, or backward counters) must be rejected
    EXPECT(!ComputeProcessCpuMetrics(100, 200, 1000, 1000 + 5000000ULL, 16).valid);
    EXPECT(!ComputeProcessCpuMetrics(500, 400, 1000, 1000 + kFiveSec, 16).valid);
    EXPECT(!ComputeProcessCpuMetrics(100, 200, 1000, 1000 + kFiveSec, 0).valid);

    // Hysteresis state machine: brief 1-scan burst must NOT throttle
    ServiceSpikeState state{};
    ProcessCpuMetrics spike{ 6.25, 100.0, true }; // 1 full core on 16-core CPU
    ProcessCpuMetrics calm{ 0.5, 8.0, true };
    EXPECT(EvaluateServiceSpike(spike, state) == ServiceSpikeDecision::None);
    EXPECT(state.spikeStreak == 1 && !state.throttled);
    EXPECT(EvaluateServiceSpike(calm, state) == ServiceSpikeDecision::None);
    EXPECT(state.spikeStreak == 0 && !state.throttled);

    // Sustained 2-scan spike engages throttle
    EXPECT(EvaluateServiceSpike(spike, state) == ServiceSpikeDecision::None);
    EXPECT(EvaluateServiceSpike(spike, state) == ServiceSpikeDecision::Throttle);
    EXPECT(state.throttled);

    // Hysteresis cooldown: 2 calm scans + 1 mid-cooldown spike resets calm streak (no flapping)
    EXPECT(EvaluateServiceSpike(calm, state) == ServiceSpikeDecision::None);
    EXPECT(EvaluateServiceSpike(calm, state) == ServiceSpikeDecision::None);
    EXPECT(state.calmStreak == 2 && state.throttled);
    EXPECT(EvaluateServiceSpike(spike, state) == ServiceSpikeDecision::None);
    EXPECT(state.calmStreak == 0 && state.throttled);

    // 3 consecutive calm scans automatically restore
    EXPECT(EvaluateServiceSpike(calm, state) == ServiceSpikeDecision::None);
    EXPECT(EvaluateServiceSpike(calm, state) == ServiceSpikeDecision::None);
    EXPECT(EvaluateServiceSpike(calm, state) == ServiceSpikeDecision::Restore);
    EXPECT(!state.throttled && state.spikeStreak == 0 && state.calmStreak == 0);

    // Priority class name labels for structured logging
    EXPECT(std::wstring(PriorityClassName(IDLE_PRIORITY_CLASS)) == L"IDLE");
    EXPECT(std::wstring(PriorityClassName(BELOW_NORMAL_PRIORITY_CLASS)) == L"BELOW_NORMAL");
    EXPECT(std::wstring(PriorityClassName(NORMAL_PRIORITY_CLASS)) == L"NORMAL");
    EXPECT(std::wstring(PriorityClassName(HIGH_PRIORITY_CLASS)) == L"HIGH");
    EXPECT(std::wstring(PriorityClassName(0)) == L"UNKNOWN");
}

void TestOverlappedPipeAudioPidsHeaderRoundTrip() {
    const std::wstring pipeName = L"\\\\.\\pipe\\EnergyStar.UnitTest.Audio." + std::to_wstring(GetCurrentProcessId());
    HANDLE server = CreateNamedPipeW(pipeName.c_str(),
        PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        1, sizeof(PipeMessage), sizeof(PipeMessage), 1000, nullptr);
    EXPECT(server != INVALID_HANDLE_VALUE);
    if (server == INVALID_HANDLE_VALUE) return;

    HANDLE stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE ioEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    bool serverOk = false;

    std::thread serverThread([&]() {
        OVERLAPPED ov{};
        ov.hEvent = ioEvent;
        BOOL connected = ConnectNamedPipe(server, &ov);
        if (!connected && GetLastError() == ERROR_IO_PENDING) {
            if (WaitForSingleObject(ioEvent, 3000) == WAIT_OBJECT_0) {
                DWORD ignored = 0;
                connected = GetOverlappedResult(server, &ov, &ignored, FALSE);
            }
        } else if (!connected && GetLastError() == ERROR_PIPE_CONNECTED) {
            connected = TRUE;
        }
        if (!connected) return;

        PipeMessage req{};
        DWORD bytes = 0;
        if (!energystar::core::PipeReadMessage(server, &req, sizeof(req), stopEvent, ioEvent, 2000, bytes)) return;
        if (bytes != kHeaderSize || req.magic != kProtocolMagic || req.action != PipeAction::AudioPids) return;
        if (req.audioSessionId != 1 || req.audioPidCount != 2 || req.audioPids[0] != 1111 || req.audioPids[1] != 2222) return;

        PipeMessage resp{};
        resp.expAudioProtection = 1;
        // AudioPids must reply with kHeaderSize so Agent's kHeaderSize ReadFile does not fail with ERROR_MORE_DATA.
        serverOk = energystar::core::PipeWriteMessage(server, &resp, kHeaderSize, stopEvent, ioEvent, 2000);
        FlushFileBuffers(server);
        DisconnectNamedPipe(server);
    });

    HANDLE client = CreateFileW(pipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    EXPECT(client != INVALID_HANDLE_VALUE);
    if (client != INVALID_HANDLE_VALUE) {
        PipeMessage msg{};
        msg.action = PipeAction::AudioPids;
        msg.audioSessionId = 1;
        msg.audioPidCount = 2;
        msg.audioPids[0] = 1111;
        msg.audioPids[1] = 2222;
        DWORD written = 0, read = 0;
        const BOOL ok = WriteFile(client, &msg, kHeaderSize, &written, nullptr) && written == kHeaderSize &&
            ReadFile(client, &msg, kHeaderSize, &read, nullptr) && read == kHeaderSize;
        EXPECT(ok != FALSE);
        EXPECT(msg.magic == kProtocolMagic);
        EXPECT(msg.expAudioProtection == 1);
        CloseHandle(client);
    }

    serverThread.join();
    EXPECT(serverOk);
    CloseHandle(ioEvent);
    CloseHandle(stopEvent);
    CloseHandle(server);
}

} // namespace

int main() {
    TestProcessTreeCycleSafety();
    TestUtf8RoundTrip();
    TestConfigParsingAndFormatting();
    TestStartupGraceAndBackgroundDelay();
    TestWhitelistParsingValidationAndDedup();
    TestBypassAndPriorityPolicies();
    TestComputeBoostPriority();
    TestDebounceAndLogRotation();
    TestProtocolLayout();
    TestOverlappedPipeConfigureAndStatusRoundTrip();
    TestDynamicServiceSpikeAlgorithm();
    TestOverlappedPipeAudioPidsHeaderRoundTrip();

    if (g_failures == 0) {
        std::cout << "All EnergyStarCore unit tests passed.\n";
        return 0;
    }
    std::cerr << g_failures << " unit test assertion(s) failed.\n";
    return 1;
}
