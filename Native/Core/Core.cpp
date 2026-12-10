#include "Core.h"
#include <algorithm>
#include <cstring>
#include <cwchar>
#include <unordered_set>

namespace energystar::core {

const wchar_t* ExtractFileName(const wchar_t* path) {
    if (!path) return L"";
    const wchar_t* lastBackslash = wcsrchr(path, L'\\');
    const wchar_t* lastSlash = wcsrchr(path, L'/');
    const wchar_t* sep = lastBackslash;
    if (lastSlash && (!sep || lastSlash > sep)) sep = lastSlash;
    return sep ? (sep + 1) : path;
}

bool IsWindowsSystemPath(const wchar_t* imagePath, const wchar_t* windowsDir) {
    if (!imagePath || imagePath[0] == L'\0' || !windowsDir || windowsDir[0] == L'\0') return false;
    size_t dirLen = wcslen(windowsDir);
    while (dirLen > 0 && (windowsDir[dirLen - 1] == L'\\' || windowsDir[dirLen - 1] == L'/')) {
        --dirLen;
    }
    if (dirLen == 0) return false;
    const size_t pathLen = wcslen(imagePath);
    if (pathLen <= dirLen) return false;
    if (_wcsnicmp(imagePath, windowsDir, dirLen) != 0) return false;
    return imagePath[dirLen] == L'\\' || imagePath[dirLen] == L'/';
}

ProcessCpuMetrics ComputeProcessCpuMetrics(
    ULONGLONG prevProcTime100ns, ULONGLONG currProcTime100ns,
    ULONGLONG prevWallTime100ns, ULONGLONG currWallTime100ns,
    DWORD logicalCpuCount) {
    ProcessCpuMetrics out{};
    if (logicalCpuCount == 0) return out;
    if (currWallTime100ns <= prevWallTime100ns) return out;
    const ULONGLONG deltaWall = currWallTime100ns - prevWallTime100ns;
    if (deltaWall < kMinCpuSampleInterval100ns) return out;
    if (currProcTime100ns < prevProcTime100ns) return out;
    const ULONGLONG deltaProc = currProcTime100ns - prevProcTime100ns;

    const double corePct = (static_cast<double>(deltaProc) * 100.0) / static_cast<double>(deltaWall);
    double sysPct = corePct / static_cast<double>(logicalCpuCount);
    if (sysPct > 100.0) sysPct = 100.0;
    if (sysPct < 0.0) sysPct = 0.0;

    out.corePercent = corePct;
    out.systemPercent = sysPct;
    out.valid = true;
    return out;
}

ServiceSpikeDecision EvaluateServiceSpike(const ProcessCpuMetrics& metrics, ServiceSpikeState& state) {
    if (!metrics.valid) return ServiceSpikeDecision::None;

    if (!state.throttled) {
        const bool isSpiking = (metrics.systemPercent >= kServiceSpikeSystemCpuPct) ||
            (metrics.corePercent >= kServiceSpikeCoreCpuPct);
        if (isSpiking) {
            ++state.spikeStreak;
            state.calmStreak = 0;
            if (state.spikeStreak >= kServiceSpikeConsecutiveScans) {
                state.throttled = true;
                state.calmStreak = 0;
                return ServiceSpikeDecision::Throttle;
            }
        } else {
            state.spikeStreak = 0;
        }
        return ServiceSpikeDecision::None;
    }

    const bool isCalm = (metrics.systemPercent <= kServiceCalmSystemCpuPct) &&
        (metrics.corePercent <= kServiceCalmCoreCpuPct);
    if (isCalm) {
        ++state.calmStreak;
        if (state.calmStreak >= kServiceCalmConsecutiveScans) {
            state.throttled = false;
            state.spikeStreak = 0;
            state.calmStreak = 0;
            return ServiceSpikeDecision::Restore;
        }
    } else {
        state.calmStreak = 0;
    }
    return ServiceSpikeDecision::None;
}

const wchar_t* PriorityClassName(DWORD priorityClass) {
    switch (priorityClass) {
    case IDLE_PRIORITY_CLASS: return L"IDLE";
    case BELOW_NORMAL_PRIORITY_CLASS: return L"BELOW_NORMAL";
    case NORMAL_PRIORITY_CLASS: return L"NORMAL";
    case ABOVE_NORMAL_PRIORITY_CLASS: return L"ABOVE_NORMAL";
    case HIGH_PRIORITY_CLASS: return L"HIGH";
    case REALTIME_PRIORITY_CLASS: return L"REALTIME";
    default: return L"UNKNOWN";
    }
}

bool IsBypassProcessName(const wchar_t* processName) {
    if (!processName || processName[0] == L'\0') return true;
    static constexpr const wchar_t* kBypass[] = {
        L"EnergyStar.exe",
        // Core Windows desktop compositor, shell, font, and text input hosts.
        L"explorer.exe", L"dwm.exe", L"sihost.exe", L"fontdrvhost.exe",
        L"TextInputHost.exe", L"ctfmon.exe",
        // Critical OS and user-mode driver hosts.
        L"csrss.exe", L"smss.exe", L"svchost.exe", L"WUDFRd.exe",
        // Windows audio isolation engine: throttling causes crackling and dropouts.
        L"audiodg.exe"
    };
    for (const wchar_t* item : kBypass) {
        if (_wcsicmp(processName, item) == 0) return true;
    }
    return false;
}

bool PreferBelowNormalPriorityName(const wchar_t* processName) {
    if (!processName || processName[0] == L'\0') return false;
    static constexpr const wchar_t* kSafeBackground[] = {
        L"RuntimeBroker.exe", L"taskhostw.exe", L"ShellHost.exe", L"dllhost.exe",
        L"StartMenuExperienceHost.exe", L"ShellExperienceHost.exe",
        L"ApplicationFrameHost.exe", L"LockApp.exe", L"TabTip.exe",
        L"igfxEM.exe", L"IGCC.exe", L"IGCCTray.exe"
    };
    for (const wchar_t* item : kSafeBackground) {
        if (_wcsicmp(processName, item) == 0) return true;
    }
    return false;
}

bool ShouldExpandForegroundDescendants(const wchar_t* processName) {
    if (!processName || processName[0] == L'\0') return false;
    static constexpr const wchar_t* kShellLaunchers[] = {
        L"explorer.exe",
        L"StartMenuExperienceHost.exe",
        L"SearchHost.exe",
        L"ShellExperienceHost.exe",
        L"RuntimeBroker.exe",
        L"sihost.exe",
        L"svchost.exe",
        L"ApplicationFrameHost.exe",
        L"taskmgr.exe"
    };
    for (const wchar_t* item : kShellLaunchers) {
        if (_wcsicmp(processName, item) == 0) return false;
    }
    return true;
}

bool IsPathExcluded(const wchar_t* imagePath, const std::vector<std::wstring>& userExclusions) {
    if (!imagePath || imagePath[0] == L'\0') return true;
    for (const auto& entry : userExclusions) {
        if (_wcsicmp(imagePath, entry.c_str()) == 0) return true;
    }
    return IsBypassProcessName(ExtractFileName(imagePath));
}

bool ValidateWhitelistPath(const wchar_t* path) {
    if (!path || path[0] == L'\0') return false;
    const size_t len = wcsnlen(path, kPathChars);
    if (len == 0 || len >= kPathChars) return false;
    // Require either drive-rooted (C:\...) or UNC (\\server\share\...) absolute path.
    const bool isDrivePath = len >= 3 &&
        ((path[0] >= L'A' && path[0] <= L'Z') || (path[0] >= L'a' && path[0] <= L'z')) &&
        path[1] == L':' && path[2] == L'\\';
    const bool isUncPath = len >= 5 && path[0] == L'\\' && path[1] == L'\\';
    if (!isDrivePath && !isUncPath) return false;
    const wchar_t* extension = wcsrchr(path, L'.');
    if (!extension || _wcsicmp(extension, L".exe") != 0) return false;
    return true;
}

bool HasDuplicatePathIgnoreCase(const std::vector<std::wstring>& list, const std::wstring& candidate) {
    for (const auto& item : list) {
        if (_wcsicmp(item.c_str(), candidate.c_str()) == 0) return true;
    }
    return false;
}

std::vector<DWORD> GetDescendants(DWORD root, const std::unordered_map<DWORD, std::vector<DWORD>>& children) {
    std::vector<DWORD> result;
    std::vector<DWORD> pending{ root };
    std::unordered_set<DWORD> visited{ root };
    for (size_t i = 0; i < pending.size(); ++i) {
        auto found = children.find(pending[i]);
        if (found == children.end()) continue;
        for (DWORD child : found->second) {
            if (visited.insert(child).second) {
                result.push_back(child);
                pending.push_back(child);
            }
        }
    }
    return result;
}

std::wstring Utf8ToWide(std::string_view utf8) {
    if (utf8.empty()) return {};
    const int needed = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring wide(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), needed);
    return wide;
}

std::string WideToUtf8(std::wstring_view wide) {
    if (wide.empty()) return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string utf8(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), utf8.data(), needed, nullptr, nullptr);
    return utf8;
}

namespace {
std::string_view StripUtf8Bom(std::string_view input) {
    if (input.size() >= 3 &&
        static_cast<unsigned char>(input[0]) == 0xEF &&
        static_cast<unsigned char>(input[1]) == 0xBB &&
        static_cast<unsigned char>(input[2]) == 0xBF) {
        input.remove_prefix(3);
    }
    return input;
}

std::string_view TrimLine(std::string_view line) {
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ' || line.back() == '\t')) {
        line.remove_suffix(1);
    }
    while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
        line.remove_prefix(1);
    }
    return line;
}
} // namespace

DWORD ClampTimingSeconds(DWORD seconds) {
    return (seconds > kMaxTimingSec) ? kMaxTimingSec : seconds;
}

namespace {
bool ParseUnsignedDword(std::string_view text, DWORD& out) {
    if (text.empty()) return false;
    ULONGLONG val = 0;
    for (char c : text) {
        if (c < '0' || c > '9') return false;
        val = val * 10 + static_cast<ULONGLONG>(c - '0');
        if (val > 0xFFFFFFFFULL) val = 0xFFFFFFFFULL;
    }
    out = static_cast<DWORD>(val);
    return true;
}
} // namespace

void ParseConfigText(std::string_view utf8Content, bool hasBattery, PowerMode& mode, DWORD& logging,
    DWORD& startupGraceSec, DWORD& throttleDelaySec, ExperimentalConfig* experimental) {
    logging = 0;
    mode = hasBattery ? PowerMode::Automatic : PowerMode::AlwaysOn;
    startupGraceSec = kDefaultStartupGraceSec;
    throttleDelaySec = kDefaultThrottleDelaySec;
    if (experimental) {
        *experimental = ExperimentalConfig{};
    }
    utf8Content = StripUtf8Bom(utf8Content);

    size_t pos = 0;
    while (pos < utf8Content.size()) {
        size_t end = utf8Content.find('\n', pos);
        if (end == std::string_view::npos) end = utf8Content.size();
        std::string_view line = TrimLine(utf8Content.substr(pos, end - pos));
        if (line == "mode=always") mode = PowerMode::AlwaysOn;
        else if (line == "mode=off") mode = PowerMode::Off;
        else if (line == "mode=auto") mode = PowerMode::Automatic;
        else if (line == "log=on") logging = 1;
        else if (line == "log=off") logging = 0;
        else if (line.starts_with("startup_grace=")) {
            DWORD parsed = kDefaultStartupGraceSec;
            if (ParseUnsignedDword(line.substr(14), parsed)) {
                startupGraceSec = ClampTimingSeconds(parsed);
            }
        } else if (line.starts_with("throttle_delay=")) {
            DWORD parsed = kDefaultThrottleDelaySec;
            if (ParseUnsignedDword(line.substr(15), parsed)) {
                throttleDelaySec = ClampTimingSeconds(parsed);
            }
        } else if (experimental && line == "timer_coalescing=on") {
            experimental->timerCoalescing = true;
        } else if (experimental && line == "timer_coalescing=off") {
            experimental->timerCoalescing = false;
        } else if (experimental && line == "memory_priority=on") {
            experimental->memoryPriority = true;
        } else if (experimental && line == "memory_priority=off") {
            experimental->memoryPriority = false;
        } else if (experimental && line == "audio_protection=on") {
            experimental->audioProtection = true;
        } else if (experimental && line == "audio_protection=off") {
            experimental->audioProtection = false;
        }
        pos = (end < utf8Content.size()) ? (end + 1) : utf8Content.size();
    }

    if (!hasBattery && mode == PowerMode::Automatic) {
        mode = PowerMode::AlwaysOn;
    }
}

std::string FormatConfigText(PowerMode mode, DWORD logging, bool hasBattery,
    DWORD startupGraceSec, DWORD throttleDelaySec, const ExperimentalConfig* experimental) {
    PowerMode effective = mode;
    if (!hasBattery && effective == PowerMode::Automatic) {
        effective = PowerMode::AlwaysOn;
    }
    std::string out = "mode=";
    out += (effective == PowerMode::Off ? "off" : effective == PowerMode::AlwaysOn ? "always" : "auto");
    out += "\nlog=";
    out += (logging ? "on" : "off");
    out += "\nstartup_grace=";
    out += std::to_string(ClampTimingSeconds(startupGraceSec));
    out += "\nthrottle_delay=";
    out += std::to_string(ClampTimingSeconds(throttleDelaySec));
    if (experimental) {
        out += "\ntimer_coalescing=";
        out += (experimental->timerCoalescing ? "on" : "off");
        out += "\nmemory_priority=";
        out += (experimental->memoryPriority ? "on" : "off");
        out += "\naudio_protection=";
        out += (experimental->audioProtection ? "on" : "off");
    }
    out += "\n";
    return out;
}

bool IsWithinStartupGrace(ULONGLONG processCreated100ns, ULONGLONG now100ns, DWORD startupGraceSec) {
    const DWORD clamped = ClampTimingSeconds(startupGraceSec);
    if (clamped == 0) return false;
    if (now100ns < processCreated100ns) return true;
    const ULONGLONG grace100ns = static_cast<ULONGLONG>(clamped) * 10000000ULL;
    return (now100ns - processCreated100ns) < grace100ns;
}

bool IsBackgroundDelayElapsed(ULONGLONG backgroundSinceMs, ULONGLONG nowMs, DWORD throttleDelaySec) {
    const DWORD clamped = ClampTimingSeconds(throttleDelaySec);
    if (clamped == 0 || backgroundSinceMs == 0) return true;
    if (nowMs < backgroundSinceMs) return false;
    const ULONGLONG delayMs = static_cast<ULONGLONG>(clamped) * 1000ULL;
    return (nowMs - backgroundSinceMs) >= delayMs;
}

std::vector<std::wstring> ParseWhitelistText(std::string_view utf8Content) {
    std::vector<std::wstring> results;
    utf8Content = StripUtf8Bom(utf8Content);

    size_t pos = 0;
    while (pos < utf8Content.size() && results.size() < kMaxExclusions) {
        size_t end = utf8Content.find('\n', pos);
        if (end == std::string_view::npos) end = utf8Content.size();
        std::string_view line = TrimLine(utf8Content.substr(pos, end - pos));
        if (!line.empty()) {
            std::wstring wide = Utf8ToWide(line);
            if (!wide.empty() && ValidateWhitelistPath(wide.c_str()) &&
                !HasDuplicatePathIgnoreCase(results, wide)) {
                results.push_back(std::move(wide));
            }
        }
        pos = (end < utf8Content.size()) ? (end + 1) : utf8Content.size();
    }
    return results;
}

std::string FormatWhitelistText(const std::vector<std::wstring>& paths) {
    std::string out;
    size_t count = 0;
    for (const auto& path : paths) {
        if (count >= kMaxExclusions) break;
        if (!ValidateWhitelistPath(path.c_str())) continue;
        out += WideToUtf8(path);
        out += '\n';
        ++count;
    }
    return out;
}

DWORD ComputeBoostPriority(DWORD currentPriority, bool isManaged, DWORD savedOriginalPriority) {
    if (!isManaged) return 0;
    if (savedOriginalPriority == 0) return NORMAL_PRIORITY_CLASS;
    if (savedOriginalPriority == IDLE_PRIORITY_CLASS || savedOriginalPriority == BELOW_NORMAL_PRIORITY_CLASS) {
        return NORMAL_PRIORITY_CLASS;
    }
    if (currentPriority == savedOriginalPriority) return 0;
    return savedOriginalPriority;
}

bool ShouldProcessDebouncedEvent(ULONGLONG nowMs, ULONGLONG& lastEventMs, ULONGLONG minIntervalMs) {
    if (lastEventMs == 0 || nowMs < lastEventMs || (nowMs - lastEventMs) >= minIntervalMs) {
        lastEventMs = nowMs;
        return true;
    }
    return false;
}

bool ShouldRotateLog(ULONGLONG currentSizeBytes, ULONGLONG maxSizeBytes) {
    return maxSizeBytes > 0 && currentSizeBytes >= maxSizeBytes;
}

bool PipeReadMessage(HANDLE pipe, void* buffer, DWORD maxSize, HANDLE stopEvent, HANDLE ioEvent, DWORD timeoutMs, DWORD& outBytes) {
    outBytes = 0;
    OVERLAPPED ov{};
    ov.hEvent = ioEvent;
    ResetEvent(ioEvent);

    // Passing nullptr for lpNumberOfBytesRead is the standard Win32 pattern for FILE_FLAG_OVERLAPPED;
    // the transferred byte count is always retrieved via GetOverlappedResult.
    BOOL ok = ReadFile(pipe, buffer, maxSize, nullptr, &ov);
    if (!ok) {
        if (GetLastError() != ERROR_IO_PENDING) return false;
        HANDLE waits[2] = { stopEvent, ioEvent };
        const DWORD waitCount = stopEvent ? 2 : 1;
        HANDLE* waitHandles = stopEvent ? waits : &ioEvent;
        const DWORD waitRes = WaitForMultipleObjects(waitCount, waitHandles, FALSE, timeoutMs);
        const DWORD expectedIo = stopEvent ? (WAIT_OBJECT_0 + 1) : WAIT_OBJECT_0;
        if (waitRes != expectedIo) {
            CancelIoEx(pipe, &ov);
            DWORD ignored = 0;
            GetOverlappedResult(pipe, &ov, &ignored, TRUE);
            return false;
        }
    }
    DWORD bytes = 0;
    if (!GetOverlappedResult(pipe, &ov, &bytes, FALSE)) return false;
    outBytes = bytes;
    return true;
}

bool PipeWriteMessage(HANDLE pipe, const void* buffer, DWORD size, HANDLE stopEvent, HANDLE ioEvent, DWORD timeoutMs) {
    OVERLAPPED ov{};
    ov.hEvent = ioEvent;
    ResetEvent(ioEvent);

    BOOL ok = WriteFile(pipe, buffer, size, nullptr, &ov);
    if (!ok) {
        if (GetLastError() != ERROR_IO_PENDING) return false;
        HANDLE waits[2] = { stopEvent, ioEvent };
        const DWORD waitCount = stopEvent ? 2 : 1;
        HANDLE* waitHandles = stopEvent ? waits : &ioEvent;
        const DWORD waitRes = WaitForMultipleObjects(waitCount, waitHandles, FALSE, timeoutMs);
        const DWORD expectedIo = stopEvent ? (WAIT_OBJECT_0 + 1) : WAIT_OBJECT_0;
        if (waitRes != expectedIo) {
            CancelIoEx(pipe, &ov);
            DWORD ignored = 0;
            GetOverlappedResult(pipe, &ov, &ignored, TRUE);
            return false;
        }
    }
    DWORD bytes = 0;
    return GetOverlappedResult(pipe, &ov, &bytes, FALSE) && bytes == size;
}

} // namespace energystar::core
