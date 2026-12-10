#include <windows.h>
#include <winsvc.h>
#include <wtsapi32.h>
#include <userenv.h>
#include <tlhelp32.h>
#include <processthreadsapi.h>
#include <shlobj.h>
#include <sddl.h>
#include <evntrace.h>
#include <evntcons.h>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <mutex>
#include <fstream>
#include <filesystem>
#include <atomic>
#include <cmath>
#include "../Core/Core.h"
#include "../Shared/Protocol.h"
#include "../App.h"

#pragma comment(lib, "Advapi32.lib")
#pragma comment(lib, "Wtsapi32.lib")
#pragma comment(lib, "Userenv.lib")

#ifndef PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
#define PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION 0x4
#endif

namespace {
constexpr DWORD kEfficiencyPriority = IDLE_PRIORITY_CLASS;
constexpr DWORD kSafeBackgroundPriority = BELOW_NORMAL_PRIORITY_CLASS;
constexpr wchar_t kProcessTraceSession[] = L"EnergyStar.ProcessTrace";
const GUID kProcessProviderGuid = { 0x22FB2CD6, 0x0E7B, 0x422B, { 0xA0, 0xC7, 0x2F, 0xAD, 0x1F, 0xD0, 0xE7, 0x16 } };

SERVICE_STATUS_HANDLE g_statusHandle{};
SERVICE_STATUS g_status{};
HANDLE g_stopEvent{};
std::mutex g_lock;
std::mutex g_logLock;
PipeMessage g_config;
HANDLE g_foregroundEvent{};
HANDLE g_processEvent{};
TRACEHANDLE g_traceSession{};
HANDLE g_traceThread{};
struct ManagedProcess {
    DWORD priority{};
    FILETIME created{};
    bool priorityApplied{};
    bool qosApplied{};
    bool dynamicService{};
    bool timerCoalesced{};
    bool memoryPriorityApplied{};
    ULONG originalMemoryPriority{ MEMORY_PRIORITY_NORMAL };
};
struct ServiceSample {
    FILETIME created{};
    ULONGLONG procTime100ns{};
    ULONGLONG wallTime100ns{};
    energystar::core::ServiceSpikeState spike{};
};
std::unordered_map<DWORD, ManagedProcess> g_managed;
std::unordered_map<DWORD, ULONGLONG> g_backgroundSince;
std::unordered_map<DWORD, ServiceSample> g_serviceSamples;
std::unordered_map<DWORD, std::unordered_set<DWORD>> g_audioPids;
std::unordered_map<DWORD, HANDLE> g_agents;
HANDLE g_jobObject{};
std::atomic<DWORD> g_managedCount{};
std::atomic<DWORD> g_startupGraceSec{ kDefaultStartupGraceSec };
std::atomic<DWORD> g_throttleDelaySec{ kDefaultThrottleDelaySec };
std::atomic<bool> g_expTimerCoalescing{ false };
std::atomic<bool> g_expMemoryPriority{ false };
std::atomic<bool> g_expAudioProtection{ false };
std::atomic<bool> g_configChanged{};
std::wstring g_dataDir;
std::wstring g_windowsDir;
DWORD g_logicalCpuCount = 1;
bool g_wasActive = false;
std::unordered_map<DWORD, DWORD> g_foregroundPids;
std::unordered_map<DWORD, std::unordered_set<DWORD>> g_previousForegroundPids;
bool g_scanLogged = false;
std::mutex g_traceDebounceLock;
ULONGLONG g_lastProcessEventMs = 0;

bool IsAudiblePid(DWORD pid) {
    if (!g_expAudioProtection.load() || pid == 0) return false;
    std::lock_guard guard(g_lock);
    for (const auto& [session, pids] : g_audioPids) {
        if (pids.contains(pid)) return true;
    }
    return false;
}

std::wstring FormatPercent(double value) {
    wchar_t buf[32]{};
    swprintf_s(buf, L"%.1f%%", value);
    return buf;
}

const wchar_t* PowerModeName(PowerMode mode) {
    switch (mode) {
    case PowerMode::Automatic: return L"auto";
    case PowerMode::AlwaysOn: return L"always";
    case PowerMode::Off: return L"off";
    default: return L"unknown";
    }
}

bool ReadUtf8File(const std::filesystem::path& path, std::string& out) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart < 0 || size.QuadPart > 1024 * 1024) {
        CloseHandle(file);
        return false;
    }
    out.resize(static_cast<size_t>(size.QuadPart));
    DWORD read = 0;
    const bool ok = size.QuadPart == 0 ||
        (ReadFile(file, out.data(), static_cast<DWORD>(size.QuadPart), &read, nullptr) && read == static_cast<DWORD>(size.QuadPart));
    CloseHandle(file);
    if (!ok) out.clear();
    return ok;
}

bool WriteUtf8File(const std::filesystem::path& path, const std::string& content) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const bool ok = content.empty() ||
        (WriteFile(file, content.data(), static_cast<DWORD>(content.size()), &written, nullptr) &&
            written == static_cast<DWORD>(content.size()));
    CloseHandle(file);
    return ok;
}

std::wstring GetProcessName(DWORD pid) {
    if (pid == 0) return L"System Idle Process";
    if (pid == 4) return L"System";
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (process) {
        wchar_t image[MAX_PATH]{};
        DWORD size = MAX_PATH;
        if (QueryFullProcessImageNameW(process, 0, image, &size)) {
            CloseHandle(process);
            const wchar_t* filePart = wcsrchr(image, L'\\');
            return filePart ? (filePart + 1) : image;
        }
        CloseHandle(process);
    }
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe{ sizeof(pe) };
        if (Process32FirstW(snapshot, &pe)) {
            do {
                if (pe.th32ProcessID == pid) {
                    CloseHandle(snapshot);
                    return pe.szExeFile;
                }
            } while (Process32NextW(snapshot, &pe));
        }
        CloseHandle(snapshot);
    }
    return L"PID " + std::to_wstring(pid);
}

bool IsLoggingEnabled() {
    std::lock_guard guard(g_lock);
    return g_config.logging != 0;
}

void Log(const wchar_t* level, const std::wstring& text, bool force = false) {
    if (!force) {
        std::lock_guard guard(g_lock);
        if (!g_config.logging) return;
    }
    std::lock_guard logGuard(g_logLock);
    SYSTEMTIME st{};
    GetLocalTime(&st);
    TIME_ZONE_INFORMATION tzi{};
    DWORD tzResult = GetTimeZoneInformation(&tzi);
    LONG bias = tzi.Bias;
    if (tzResult == TIME_ZONE_ID_DAYLIGHT) bias += tzi.DaylightBias;
    else if (tzResult == TIME_ZONE_ID_STANDARD) bias += tzi.StandardBias;
    LONG offsetMinutes = -bias;
    wchar_t tzSign = offsetMinutes >= 0 ? L'+' : L'-';
    LONG absOffset = std::abs(offsetMinutes);
    LONG tzHours = absOffset / 60;
    LONG tzMins = absOffset % 60;

    wchar_t timeBuf[64]{};
    swprintf_s(timeBuf, L"%04d-%02d-%02d %02d:%02d:%02d.%03d %c%02d:%02d",
        st.wYear, st.wMonth, st.wDay,
        st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
        tzSign, tzHours, tzMins);

    try {
        const std::filesystem::path logPath = std::filesystem::path(g_dataDir) / L"EnergyStar.log";
        std::error_code ec;
        const auto currentSize = std::filesystem::exists(logPath, ec) ? std::filesystem::file_size(logPath, ec) : 0;
        if (!ec && energystar::core::ShouldRotateLog(currentSize, energystar::core::kDefaultLogMaxBytes)) {
            const std::filesystem::path backupPath = std::filesystem::path(g_dataDir) / L"EnergyStar.log.1";
            MoveFileExW(logPath.c_str(), backupPath.c_str(), MOVEFILE_REPLACE_EXISTING);
        }
        HANDLE file = CreateFileW(logPath.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            std::wstring line = std::wstring(timeBuf) + L" [" + level + L"] " + text + L"\r\n";
            std::string utf8 = energystar::core::WideToUtf8(line);
            DWORD written = 0;
            WriteFile(file, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
            CloseHandle(file);
        }
    } catch (...) {
    }
}

std::wstring GetDataDirectory() {
    wchar_t module[MAX_PATH]{};
    if (!GetModuleFileNameW(nullptr, module, MAX_PATH)) return {};
    std::filesystem::path directory = std::filesystem::path(module).parent_path();
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    return directory.wstring();
}

void MigrateLegacySettings() {
    std::error_code error;
    if (std::filesystem::exists(std::filesystem::path(g_dataDir) / L"EnergyStar.conf", error)) return;
    PWSTR known = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_ProgramData, 0, nullptr, &known))) return;
    const std::filesystem::path legacy = std::filesystem::path(known) / L"EnergyStar";
    CoTaskMemFree(known);
    for (const wchar_t* name : { L"EnergyStar.conf", L"whitelist.conf" }) {
        const std::filesystem::path source = legacy / name;
        if (std::filesystem::exists(source, error))
            std::filesystem::copy_file(source, std::filesystem::path(g_dataDir) / name,
                std::filesystem::copy_options::skip_existing, error);
    }
}

bool IsExcluded(DWORD pid) {
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return true;
    wchar_t image[MAX_PATH]{};
    DWORD size = MAX_PATH;
    bool excluded = true;
    if (QueryFullProcessImageNameW(process, 0, image, &size)) {
        std::vector<std::wstring> exclusions;
        {
            std::lock_guard guard(g_lock);
            exclusions.reserve(g_config.exclusionCount);
            for (DWORD i = 0; i < g_config.exclusionCount; ++i)
                exclusions.emplace_back(g_config.exclusions[i]);
        }
        excluded = energystar::core::IsPathExcluded(image, exclusions);
    }
    CloseHandle(process);
    return excluded;
}

bool PreferBelowNormalPriority(HANDLE process) {
    wchar_t image[MAX_PATH]{};
    DWORD size = MAX_PATH;
    if (!QueryFullProcessImageNameW(process, 0, image, &size)) return false;
    return energystar::core::PreferBelowNormalPriorityName(energystar::core::ExtractFileName(image));
}

void Restore(DWORD pid, bool logRestore = true, bool boost = false) {
    auto it = g_managed.find(pid);
    if (it == g_managed.end()) return;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_SET_INFORMATION, FALSE, pid);
    if (!process) {
        DWORD sessionId = 0;
        if (!ProcessIdToSessionId(pid, &sessionId)) {
            g_managed.erase(it);
            g_managedCount = static_cast<DWORD>(g_managed.size());
        }
        return;
    }
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(process, &created, &exited, &kernel, &user) ||
        CompareFileTime(&created, &it->second.created) != 0) {
        CloseHandle(process);
        g_managed.erase(it);
        g_managedCount = static_cast<DWORD>(g_managed.size());
        return;
    }
    BOOL qosRestored = TRUE;
    if (it->second.qosApplied || it->second.timerCoalesced) {
        PROCESS_POWER_THROTTLING_STATE state{};
        state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
        // Single SetProcessInformation call replaces the entire ProcessPowerThrottling state:
        // - boost: HighQoS (EXECUTION_SPEED forced off) + timer coalescing returned to OS default.
        // - restore: both EcoQoS and timer coalescing returned to OS default (0/0).
        state.ControlMask = (boost && it->second.qosApplied) ? PROCESS_POWER_THROTTLING_EXECUTION_SPEED : 0;
        state.StateMask = 0;
        qosRestored = SetProcessInformation(process, ProcessPowerThrottling, &state, sizeof(state));
    }
    if (it->second.memoryPriorityApplied) {
        MEMORY_PRIORITY_INFORMATION memInfo{};
        memInfo.MemoryPriority = boost ? MEMORY_PRIORITY_NORMAL : it->second.originalMemoryPriority;
        SetProcessInformation(process, ProcessMemoryPriority, &memInfo, sizeof(memInfo));
    }
    DWORD priority = it->second.priority;
    if (boost && (priority == IDLE_PRIORITY_CLASS || priority == BELOW_NORMAL_PRIORITY_CLASS)) {
        priority = NORMAL_PRIORITY_CLASS;
    }
    BOOL priorityRestored = TRUE;
    if (it->second.priorityApplied) {
        priorityRestored = SetPriorityClass(process, priority);
    }
    const bool changed = (it->second.qosApplied && qosRestored) ||
        (it->second.priorityApplied && priorityRestored);
    if (logRestore && changed && IsLoggingEnabled()) {
        try {
            const wchar_t* tag = it->second.dynamicService ? L"[SERVICE] " : L"[APP] ";
            std::wstring expSuffix;
            if (it->second.timerCoalesced) expSuffix += L", timer_coalesce=restored";
            if (it->second.memoryPriorityApplied) expSuffix += L", mem_prio=restored";
            Log(L"INFO", std::wstring(tag) + (boost ? L"Boosted " : L"Restored ") + GetProcessName(pid) +
                L" (PID " + std::to_wstring(pid) + L", priority=" +
                energystar::core::PriorityClassName(priority) +
                L", ecoqos=" + (boost ? L"high" : L"default") + expSuffix + L").");
        } catch (...) {
        }
    }
    CloseHandle(process);
    if (qosRestored && priorityRestored) {
        g_managed.erase(it);
        g_managedCount = static_cast<DWORD>(g_managed.size());
    }
}

ULONGLONG FileTimeToU64(const FILETIME& ft) {
    ULARGE_INTEGER uli{};
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    return uli.QuadPart;
}

void Throttle(DWORD pid) {
    if (!pid || IsExcluded(pid)) return;
    if (IsAudiblePid(pid)) return;
    if (g_managed.contains(pid)) return;

    const DWORD throttleDelaySec = g_throttleDelaySec.load();
    auto bgIt = g_backgroundSince.find(pid);
    if (bgIt != g_backgroundSince.end()) {
        if (!energystar::core::IsBackgroundDelayElapsed(bgIt->second, GetTickCount64(), throttleDelaySec)) {
            return;
        }
        g_backgroundSince.erase(bgIt);
    }

    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_SET_INFORMATION, FALSE, pid);
    if (!process) return;
    DWORD original = GetPriorityClass(process);
    if (!original) { CloseHandle(process); return; }
    // Respect latency-critical apps (e.g. OBS, audio DAWs, VR runtimes) that explicitly elevated priority.
    if (original == HIGH_PRIORITY_CLASS || original == REALTIME_PRIORITY_CLASS) {
        CloseHandle(process);
        return;
    }
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(process, &created, &exited, &kernel, &user)) { CloseHandle(process); return; }

    const DWORD startupGraceSec = g_startupGraceSec.load();
    if (startupGraceSec > 0) {
        FILETIME nowFt{};
        GetSystemTimeAsFileTime(&nowFt);
        if (energystar::core::IsWithinStartupGrace(FileTimeToU64(created), FileTimeToU64(nowFt), startupGraceSec)) {
            CloseHandle(process);
            return;
        }
    }

    BOOL qosApplied = FALSE;
    bool timerCoalesced = false;
    if (g_expTimerCoalescing.load()) {
        // SetProcessInformation(ProcessPowerThrottling) replaces the full mask on each call,
        // so combine EcoQoS and timer coalescing in one call; fall back to EcoQoS-only on Win10.
        PROCESS_POWER_THROTTLING_STATE combined{};
        combined.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
        combined.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
        combined.StateMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
        if (SetProcessInformation(process, ProcessPowerThrottling, &combined, sizeof(combined))) {
            qosApplied = TRUE;
            timerCoalesced = true;
        }
    }
    if (!qosApplied) {
        PROCESS_POWER_THROTTLING_STATE state{};
        state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
        state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
        state.StateMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
        qosApplied = SetProcessInformation(process, ProcessPowerThrottling, &state, sizeof(state));
    }
    const DWORD backgroundPriority = PreferBelowNormalPriority(process) ? kSafeBackgroundPriority : kEfficiencyPriority;
    BOOL priorityApplied = SetPriorityClass(process, backgroundPriority);
    DWORD prioErr = priorityApplied ? 0 : GetLastError();

    bool memoryPriorityApplied = false;
    ULONG originalMemPrio = MEMORY_PRIORITY_NORMAL;
    if (g_expMemoryPriority.load()) {
        MEMORY_PRIORITY_INFORMATION memInfo{};
        if (GetProcessInformation(process, ProcessMemoryPriority, &memInfo, sizeof(memInfo)) &&
            memInfo.MemoryPriority > MEMORY_PRIORITY_VERY_LOW) {
            originalMemPrio = memInfo.MemoryPriority;
            MEMORY_PRIORITY_INFORMATION lowMem{};
            lowMem.MemoryPriority = MEMORY_PRIORITY_VERY_LOW;
            memoryPriorityApplied = SetProcessInformation(process, ProcessMemoryPriority, &lowMem, sizeof(lowMem)) != FALSE;
        }
    }

    if (priorityApplied || qosApplied || timerCoalesced || memoryPriorityApplied) {
        g_managed[pid] = ManagedProcess{
            original, created, priorityApplied != FALSE, qosApplied != FALSE,
            false, timerCoalesced, memoryPriorityApplied, originalMemPrio
        };
        g_managedCount = static_cast<DWORD>(g_managed.size());
        if (IsLoggingEnabled()) {
            try {
                std::wstring procName = GetProcessName(pid);
                if (!priorityApplied) {
                    Log(L"WARN", L"[APP] SetPriorityClass failed for " + procName + L" (PID " + std::to_wstring(pid) + L", error " + std::to_wstring(prioErr) + L").");
                }
                Log(L"INFO", L"[APP] Throttled " + procName + L" (PID " + std::to_wstring(pid) +
                    L", priority=" + energystar::core::PriorityClassName(priorityApplied ? backgroundPriority : original) +
                    L", ecoqos=" + (qosApplied ? L"on" : L"unchanged") + L").");
                if (timerCoalesced || memoryPriorityApplied) {
                    Log(L"INFO", L"[EXPERIMENTAL] Applied to " + procName + L" (PID " + std::to_wstring(pid) +
                        L", timer_coalesce=" + (timerCoalesced ? L"on" : L"off") +
                        L", mem_prio=" + (memoryPriorityApplied ? L"VERY_LOW" : L"unchanged") + L").");
                }
            } catch (...) {
            }
        }
    }
    CloseHandle(process);
}

bool ThrottleDynamicService(DWORD pid, const std::wstring& procName, const FILETIME& created,
    DWORD originalPriority, const energystar::core::ProcessCpuMetrics& metrics) {
    if (g_managed.contains(pid)) return true;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_SET_INFORMATION, FALSE, pid);
    if (!process) return false;
    FILETIME curCreated{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(process, &curCreated, &exited, &kernel, &user) ||
        CompareFileTime(&curCreated, &created) != 0) {
        CloseHandle(process);
        return false;
    }

    PROCESS_POWER_THROTTLING_STATE state{};
    state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    state.StateMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    BOOL qosApplied = SetProcessInformation(process, ProcessPowerThrottling, &state, sizeof(state));
    BOOL priorityApplied = SetPriorityClass(process, kEfficiencyPriority);
    DWORD prioErr = priorityApplied ? 0 : GetLastError();
    CloseHandle(process);

    if (priorityApplied || qosApplied) {
        g_managed[pid] = ManagedProcess{ originalPriority, created, priorityApplied != FALSE, qosApplied != FALSE, true };
        g_managedCount = static_cast<DWORD>(g_managed.size());
        if (IsLoggingEnabled()) {
            try {
                if (!priorityApplied) {
                    Log(L"WARN", L"[SERVICE] SetPriorityClass failed for " + procName + L" (PID " + std::to_wstring(pid) + L", error " + std::to_wstring(prioErr) + L").");
                }
                Log(L"INFO", L"[SERVICE] CPU spike detected: " + procName + L" (PID " + std::to_wstring(pid) +
                    L", cpu=" + FormatPercent(metrics.systemPercent) + L" sys / " +
                    FormatPercent(metrics.corePercent) + L" core, streak=" +
                    std::to_wstring(energystar::core::kServiceSpikeConsecutiveScans) + L"/" +
                    std::to_wstring(energystar::core::kServiceSpikeConsecutiveScans) +
                    L") -> Throttled (priority=" +
                    energystar::core::PriorityClassName(priorityApplied ? kEfficiencyPriority : originalPriority) +
                    L", ecoqos=" + (qosApplied ? L"on" : L"unchanged") + L").");
            } catch (...) {
            }
        }
        return true;
    }
    return false;
}

void EvaluateSession0Service(DWORD pid, ULONGLONG nowFtU64, ULONGLONG nowMono100ns) {
    if (pid == 0 || pid == 4 || IsExcluded(pid)) return;

    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return;

    wchar_t image[MAX_PATH]{};
    DWORD size = MAX_PATH;
    const bool hasImage = QueryFullProcessImageNameW(process, 0, image, &size) != FALSE;
    FILETIME created{}, exited{}, kernel{}, user{};
    const bool hasTimes = GetProcessTimes(process, &created, &exited, &kernel, &user) != FALSE;
    const DWORD currentPriority = GetPriorityClass(process);
    CloseHandle(process);

    if (!hasImage || !hasTimes || currentPriority == 0) return;
    if (energystar::core::IsWindowsSystemPath(image, g_windowsDir.c_str())) return;

    const bool alreadyManaged = g_managed.contains(pid);
    // Respect services that explicitly raised or lowered their own priority.
    if (!alreadyManaged && currentPriority != NORMAL_PRIORITY_CLASS) return;

    const DWORD startupGraceSec = g_startupGraceSec.load();
    if (!alreadyManaged && startupGraceSec > 0 &&
        energystar::core::IsWithinStartupGrace(FileTimeToU64(created), nowFtU64, startupGraceSec)) {
        return;
    }

    const ULONGLONG procTime100ns = FileTimeToU64(kernel) + FileTimeToU64(user);
    auto& sample = g_serviceSamples[pid];
    if (sample.wallTime100ns == 0 || nowMono100ns < sample.wallTime100ns || CompareFileTime(&created, &sample.created) != 0) {
        sample.created = created;
        sample.procTime100ns = procTime100ns;
        sample.wallTime100ns = nowMono100ns;
        sample.spike = energystar::core::ServiceSpikeState{};
        sample.spike.throttled = alreadyManaged;
        return;
    }

    const auto metrics = energystar::core::ComputeProcessCpuMetrics(
        sample.procTime100ns, procTime100ns,
        sample.wallTime100ns, nowMono100ns,
        g_logicalCpuCount);
    if (!metrics.valid) {
        // Too soon since last sample (e.g. ETW wake-up < 1s); preserve baseline.
        return;
    }

    sample.procTime100ns = procTime100ns;
    sample.wallTime100ns = nowMono100ns;
    sample.spike.throttled = alreadyManaged;

    const auto decision = energystar::core::EvaluateServiceSpike(metrics, sample.spike);
    if (decision == energystar::core::ServiceSpikeDecision::Throttle) {
        const std::wstring procName = energystar::core::ExtractFileName(image);
        if (!ThrottleDynamicService(pid, procName, created, currentPriority, metrics)) {
            sample.spike.throttled = false;
        }
    } else if (decision == energystar::core::ServiceSpikeDecision::Restore) {
        const std::wstring procName = energystar::core::ExtractFileName(image);
        Restore(pid, false, false);
        if (IsLoggingEnabled()) {
            try {
                Log(L"INFO", L"[SERVICE] CPU calmed: " + procName + L" (PID " + std::to_wstring(pid) +
                    L", cpu=" + FormatPercent(metrics.systemPercent) + L" sys / " +
                    FormatPercent(metrics.corePercent) + L" core, calm=" +
                    std::to_wstring(energystar::core::kServiceCalmConsecutiveScans) + L"/" +
                    std::to_wstring(energystar::core::kServiceCalmConsecutiveScans) +
                    L") -> Restored (priority=NORMAL, ecoqos=default).");
            } catch (...) {
            }
        }
    }
}

void Boost(DWORD pid) {
    if (!pid || IsExcluded(pid)) return;
    auto it = g_managed.find(pid);
    const bool isManaged = it != g_managed.end();
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_SET_INFORMATION, FALSE, pid);
    if (!process) {
        if (isManaged) {
            DWORD sessionId = 0;
            if (!ProcessIdToSessionId(pid, &sessionId)) {
                g_managed.erase(it);
                g_managedCount = static_cast<DWORD>(g_managed.size());
            }
        }
        return;
    }
    bool sameProcess = false;
    DWORD savedOriginal = 0;
    bool hadTimerCoalesced = false;
    bool hadMemoryPriority = false;
    if (isManaged) {
        FILETIME created{}, exited{}, kernel{}, user{};
        sameProcess = GetProcessTimes(process, &created, &exited, &kernel, &user) &&
            CompareFileTime(&created, &it->second.created) == 0;
        if (!sameProcess) {
            g_managed.erase(it);
            g_managedCount = static_cast<DWORD>(g_managed.size());
        } else {
            savedOriginal = it->second.priority;
            hadTimerCoalesced = it->second.timerCoalesced;
            hadMemoryPriority = it->second.memoryPriorityApplied;
        }
    }
    PROCESS_POWER_THROTTLING_STATE state{};
    state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    // Single call sets HighQoS (EXECUTION_SPEED=0) and clears IGNORE_TIMER_RESOLUTION back to OS default.
    state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    state.StateMask = 0;
    BOOL qosOff = SetProcessInformation(process, ProcessPowerThrottling, &state, sizeof(state));
    if (hadMemoryPriority) {
        MEMORY_PRIORITY_INFORMATION memInfo{};
        memInfo.MemoryPriority = MEMORY_PRIORITY_NORMAL;
        SetProcessInformation(process, ProcessMemoryPriority, &memInfo, sizeof(memInfo));
    }
    BOOL priorityOk = TRUE;
    const DWORD currentPriority = GetPriorityClass(process);
    const DWORD targetPriority = energystar::core::ComputeBoostPriority(currentPriority, sameProcess, savedOriginal);
    if (targetPriority != 0) {
        priorityOk = SetPriorityClass(process, targetPriority);
    }
    CloseHandle(process);
    if (sameProcess && qosOff && priorityOk) {
        if (IsLoggingEnabled()) {
            try {
                const DWORD finalPrio = targetPriority != 0 ? targetPriority : currentPriority;
                std::wstring procName = GetProcessName(pid);
                Log(L"INFO", L"[APP] Boosted " + procName + L" (PID " + std::to_wstring(pid) +
                    L", priority=" + energystar::core::PriorityClassName(finalPrio) + L", ecoqos=high).");
                if (hadTimerCoalesced || hadMemoryPriority) {
                    Log(L"INFO", L"[EXPERIMENTAL] Restored on boost for " + procName + L" (PID " + std::to_wstring(pid) +
                        L", timer_coalesce=" + (hadTimerCoalesced ? L"restored" : L"n/a") +
                        L", mem_prio=" + (hadMemoryPriority ? L"NORMAL" : L"n/a") + L").");
                }
            } catch (...) {
            }
        }
        auto currentIt = g_managed.find(pid);
        if (currentIt != g_managed.end()) {
            g_managed.erase(currentIt);
            g_managedCount = static_cast<DWORD>(g_managed.size());
        }
    }
}

struct ProcessTreeSnapshot {
    std::unordered_map<DWORD, std::vector<DWORD>> children;
    std::unordered_map<DWORD, DWORD> parentOf;
};

ProcessTreeSnapshot GetProcessTree() {
    ProcessTreeSnapshot snapshotData;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return snapshotData;
    PROCESSENTRY32W entry{ sizeof(entry) };
    if (Process32FirstW(snapshot, &entry)) do {
        snapshotData.children[entry.th32ParentProcessID].push_back(entry.th32ProcessID);
        snapshotData.parentOf[entry.th32ProcessID] = entry.th32ParentProcessID;
    } while (Process32NextW(snapshot, &entry));
    CloseHandle(snapshot);
    return snapshotData;
}

std::vector<DWORD> GetDescendants(DWORD root, const std::unordered_map<DWORD, std::vector<DWORD>>& children) {
    return energystar::core::GetDescendants(root, children);
}

bool ShouldExpandForegroundTree(DWORD pid) {
    if (!pid) return false;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return false;
    wchar_t image[MAX_PATH]{};
    DWORD size = MAX_PATH;
    bool expand = false;
    if (QueryFullProcessImageNameW(process, 0, image, &size)) {
        expand = energystar::core::ShouldExpandForegroundDescendants(energystar::core::ExtractFileName(image));
    }
    CloseHandle(process);
    return expand;
}

std::unordered_set<DWORD> GetActiveSessions() {
    std::unordered_set<DWORD> active;
    PWTS_SESSION_INFOW sessions = nullptr;
    DWORD count = 0;
    if (!WTSEnumerateSessionsW(WTS_CURRENT_SERVER_HANDLE, 0, 1, &sessions, &count)) return active;
    for (DWORD i = 0; i < count; ++i)
        if (sessions[i].State == WTSActive) active.insert(sessions[i].SessionId);
    WTSFreeMemory(sessions);
    return active;
}

bool IsSessionActive(DWORD sessionId) {
    WTS_CONNECTSTATE_CLASS* state = nullptr;
    DWORD bytes = 0;
    const bool ok = WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, sessionId,
        WTSConnectState, reinterpret_cast<LPWSTR*>(&state), &bytes);
    const bool active = ok && state && *state == WTSActive;
    if (ok && state) WTSFreeMemory(state);
    return active;
}

bool AgentRunning(DWORD sessionId);

void ScanProcesses() {
    const auto activeSessions = GetActiveSessions();
    if (!g_scanLogged) {
        g_scanLogged = true;
        Log(L"INFO", L"[SYSTEM] Scanning user-session apps and monitoring Session 0 third-party services for CPU spikes (CPUs=" +
            std::to_wstring(g_logicalCpuCount) + L").");
    }
    FILETIME nowFt{};
    GetSystemTimeAsFileTime(&nowFt);
    const ULONGLONG nowFtU64 = FileTimeToU64(nowFt);
    ULONGLONG nowMono100ns = 0;
    if (!QueryUnbiasedInterruptTime(&nowMono100ns)) {
        nowMono100ns = GetTickCount64() * 10000ULL;
    }

    auto tree = GetProcessTree();
    std::unordered_map<DWORD, DWORD> foreground;
    std::unordered_map<DWORD, std::unordered_set<DWORD>> sessionAudioPids;
    {
        std::lock_guard guard(g_lock);
        foreground = g_foregroundPids;
        for (auto it = g_audioPids.begin(); it != g_audioPids.end();) {
            if (!activeSessions.contains(it->first)) it = g_audioPids.erase(it);
            else ++it;
        }
        if (g_expAudioProtection.load()) {
            sessionAudioPids = g_audioPids;
        }
    }
    std::unordered_map<DWORD, std::unordered_set<DWORD>> foregroundTrees;
    for (const auto& [session, pid] : foreground) {
        if (!pid || !activeSessions.contains(session) || !AgentRunning(session)) continue;
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!process) continue;
        DWORD processSession = 0;
        const bool valid = ProcessIdToSessionId(pid, &processSession) && processSession == session;
        CloseHandle(process);
        if (!valid) continue;
        auto& foregroundTree = foregroundTrees[session];
        foregroundTree.insert(pid);
        if (ShouldExpandForegroundTree(pid)) {
            for (DWORD child : GetDescendants(pid, tree.children)) foregroundTree.insert(child);
        }
    }
    // Expand active audio PIDs to include non-shell parent app trees (e.g. Chromium/Electron
    // audio utility child -> parent browser + decoding renderer tabs) while never expanding
    // shell launchers such as explorer.exe or svchost.exe.
    std::unordered_set<DWORD> audiblePids;
    for (const auto& [session, pids] : sessionAudioPids) {
        for (DWORD audioPid : pids) {
            if (!audioPid) continue;
            audiblePids.insert(audioPid);
            if (ShouldExpandForegroundTree(audioPid)) {
                for (DWORD child : GetDescendants(audioPid, tree.children)) audiblePids.insert(child);
            }
            auto parentIt = tree.parentOf.find(audioPid);
            if (parentIt != tree.parentOf.end() && parentIt->second != 0 &&
                ShouldExpandForegroundTree(parentIt->second)) {
                DWORD parentSession = 0;
                if (ProcessIdToSessionId(parentIt->second, &parentSession) && parentSession == session) {
                    audiblePids.insert(parentIt->second);
                    for (DWORD siblingOrChild : GetDescendants(parentIt->second, tree.children)) {
                        audiblePids.insert(siblingOrChild);
                    }
                }
            }
        }
    }
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return;
    PROCESSENTRY32W entry{ sizeof(entry) };
    if (Process32FirstW(snapshot, &entry)) do {
        DWORD ownerSession = 0;
        if (!ProcessIdToSessionId(entry.th32ProcessID, &ownerSession)) continue;
        if (ownerSession == 0) {
            EvaluateSession0Service(entry.th32ProcessID, nowFtU64, nowMono100ns);
        } else if (activeSessions.contains(ownerSession)) {
            const auto found = foregroundTrees.find(ownerSession);
            if (found == foregroundTrees.end()) {
                if (g_managed.contains(entry.th32ProcessID)) Restore(entry.th32ProcessID, false);
                continue;
            }
            if (found->second.contains(entry.th32ProcessID)) {
                g_backgroundSince.erase(entry.th32ProcessID);
                auto itFg = foreground.find(ownerSession);
                if (IsLoggingEnabled() && itFg != foreground.end() && itFg->second != 0 &&
                    entry.th32ProcessID != itFg->second && g_managed.contains(entry.th32ProcessID)) {
                    try {
                        Log(L"INFO", L"[APP] Boosted child " + GetProcessName(entry.th32ProcessID) +
                            L" (PID " + std::to_wstring(entry.th32ProcessID) + L") of foreground PID " +
                            std::to_wstring(itFg->second) + L".");
                    } catch (...) {
                    }
                }
                Restore(entry.th32ProcessID, false, true);
            } else if (audiblePids.contains(entry.th32ProcessID)) {
                if (g_managed.contains(entry.th32ProcessID)) {
                    if (IsLoggingEnabled()) {
                        try {
                            Log(L"INFO", L"[EXPERIMENTAL] Audio protection: restoring " +
                                GetProcessName(entry.th32ProcessID) + L" (PID " +
                                std::to_wstring(entry.th32ProcessID) + L") while audio is active.");
                        } catch (...) {
                        }
                    }
                    Restore(entry.th32ProcessID, false, true);
                }
            } else {
                Throttle(entry.th32ProcessID);
            }
        }
    } while (Process32NextW(snapshot, &entry));
    CloseHandle(snapshot);
    for (auto it = g_managed.begin(); it != g_managed.end();) {
        HANDLE process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, it->first);
        if (!process) {
            DWORD sessionId = 0;
            if (!ProcessIdToSessionId(it->first, &sessionId)) {
                it = g_managed.erase(it);
                g_managedCount = static_cast<DWORD>(g_managed.size());
            } else {
                ++it;
            }
            continue;
        }
        FILETIME created{}, exited{}, kernel{}, user{};
        const bool stillAlive = WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
        bool sameProcess = stillAlive && GetProcessTimes(process, &created, &exited, &kernel, &user) &&
            CompareFileTime(&created, &it->second.created) == 0;
        CloseHandle(process);
        if (!sameProcess) { it = g_managed.erase(it); g_managedCount = static_cast<DWORD>(g_managed.size()); continue; }
        ++it;
    }
    for (auto it = g_serviceSamples.begin(); it != g_serviceSamples.end();) {
        DWORD sessionId = 0;
        if (!ProcessIdToSessionId(it->first, &sessionId) || sessionId != 0) {
            it = g_serviceSamples.erase(it);
        } else {
            ++it;
        }
    }
    const DWORD throttleDelaySec = g_throttleDelaySec.load();
    const ULONGLONG nowMs = GetTickCount64();
    for (auto it = g_backgroundSince.begin(); it != g_backgroundSince.end();) {
        DWORD sessionId = 0;
        if (!ProcessIdToSessionId(it->first, &sessionId) ||
            energystar::core::IsBackgroundDelayElapsed(it->second, nowMs, throttleDelaySec)) {
            it = g_backgroundSince.erase(it);
        } else {
            ++it;
        }
    }
}

void ApplyForegroundChanges() {
    std::unordered_map<DWORD, std::unordered_set<DWORD>> previous;
    {
        std::lock_guard guard(g_lock);
        previous.swap(g_previousForegroundPids);
    }
    if (previous.empty()) return;

    auto tree = GetProcessTree();
    for (const auto& [session, prevPids] : previous) {
        DWORD currentPid = 0;
        {
            std::lock_guard guard(g_lock);
            auto it = g_foregroundPids.find(session);
            if (it != g_foregroundPids.end()) currentPid = it->second;
        }
        if (!currentPid || !IsSessionActive(session) || !AgentRunning(session)) continue;

        std::unordered_set<DWORD> currentTree;
        currentTree.insert(currentPid);
        if (ShouldExpandForegroundTree(currentPid)) {
            for (DWORD child : GetDescendants(currentPid, tree.children)) currentTree.insert(child);
        }
        for (DWORD pid : currentTree) {
            g_backgroundSince.erase(pid);
            Boost(pid);
        }

        std::unordered_set<DWORD> previousTree;
        for (DWORD prevPid : prevPids) {
            if (!prevPid || prevPid == currentPid) continue;
            previousTree.insert(prevPid);
            if (ShouldExpandForegroundTree(prevPid)) {
                for (DWORD child : GetDescendants(prevPid, tree.children)) previousTree.insert(child);
            }
        }
        const DWORD throttleDelaySec = g_throttleDelaySec.load();
        const ULONGLONG nowMs = GetTickCount64();
        for (DWORD pid : previousTree) {
            if (!currentTree.contains(pid)) {
                if (throttleDelaySec == 0) {
                    Throttle(pid);
                } else {
                    g_backgroundSince.try_emplace(pid, nowMs);
                }
            }
        }
    }
}

bool HasSystemBattery() {
    SYSTEM_POWER_STATUS power{};
    if (GetSystemPowerStatus(&power)) {
        if (power.BatteryFlag & 128) return false;
        if (power.BatteryFlag == 255 && power.BatteryLifePercent == 255) return false;
        return true;
    }
    return false;
}

void LoadConfig() {
    std::lock_guard guard(g_lock);
    const bool hasBattery = HasSystemBattery();
    std::string configText;
    ReadUtf8File(std::filesystem::path(g_dataDir) / L"EnergyStar.conf", configText);
    energystar::core::ExperimentalConfig exp{};
    energystar::core::ParseConfigText(configText, hasBattery, g_config.mode, g_config.logging,
        g_config.startupGraceSec, g_config.throttleDelaySec, &exp);
    g_config.expTimerCoalescing = exp.timerCoalescing ? 1 : 0;
    g_config.expMemoryPriority = exp.memoryPriority ? 1 : 0;
    g_config.expAudioProtection = exp.audioProtection ? 1 : 0;
    g_startupGraceSec.store(g_config.startupGraceSec);
    g_throttleDelaySec.store(g_config.throttleDelaySec);
    g_expTimerCoalescing.store(exp.timerCoalescing);
    g_expMemoryPriority.store(exp.memoryPriority);
    g_expAudioProtection.store(exp.audioProtection);

    g_config.exclusionCount = 0;
    std::string whitelistText;
    if (ReadUtf8File(std::filesystem::path(g_dataDir) / L"whitelist.conf", whitelistText)) {
        const auto parsed = energystar::core::ParseWhitelistText(whitelistText);
        for (const auto& entry : parsed) {
            if (g_config.exclusionCount >= kMaxExclusions) break;
            wchar_t full[MAX_PATH]{};
            const DWORD length = GetFullPathNameW(entry.c_str(), MAX_PATH, full, nullptr);
            if (length > 0 && length < MAX_PATH && energystar::core::ValidateWhitelistPath(full))
                wcscpy_s(g_config.exclusions[g_config.exclusionCount++], full);
        }
    }
}

bool SaveConfig(const PipeMessage& input) {
    if (input.exclusionCount > kMaxExclusions || input.mode > PowerMode::Off) return false;
    std::vector<std::wstring> validated;
    validated.reserve(input.exclusionCount);
    for (DWORD i = 0; i < input.exclusionCount; ++i) {
        const wchar_t* end = static_cast<const wchar_t*>(wmemchr(input.exclusions[i], L'\0', kPathChars));
        if (!end || !energystar::core::ValidateWhitelistPath(input.exclusions[i])) return false;
        wchar_t canonical[MAX_PATH]{};
        const DWORD canonicalLength = GetFullPathNameW(input.exclusions[i], MAX_PATH, canonical, nullptr);
        if (canonicalLength == 0 || canonicalLength >= MAX_PATH) return false;
        if (!energystar::core::HasDuplicatePathIgnoreCase(validated, canonical)) {
            validated.emplace_back(canonical);
        }
    }
    bool loggingJustEnabled = false;
    {
        std::lock_guard guard(g_lock);
        loggingJustEnabled = (!g_config.logging && input.logging);
    }
    const std::filesystem::path configFile = std::filesystem::path(g_dataDir) / L"EnergyStar.conf";
    const std::filesystem::path listFile = std::filesystem::path(g_dataDir) / L"whitelist.conf";
    const std::filesystem::path configTemp = std::filesystem::path(g_dataDir) / L"EnergyStar.conf.tmp";
    const std::filesystem::path listTemp = std::filesystem::path(g_dataDir) / L"whitelist.conf.tmp";

    energystar::core::ExperimentalConfig exp{};
    exp.timerCoalescing = input.expTimerCoalescing != 0;
    exp.memoryPriority = input.expMemoryPriority != 0;
    exp.audioProtection = input.expAudioProtection != 0;
    const std::string configUtf8 = energystar::core::FormatConfigText(
        input.mode, input.logging, HasSystemBattery(), input.startupGraceSec, input.throttleDelaySec, &exp);
    if (!WriteUtf8File(configTemp, configUtf8)) return false;

    const std::string listUtf8 = energystar::core::FormatWhitelistText(validated);
    if (!WriteUtf8File(listTemp, listUtf8)) {
        DeleteFileW(configTemp.c_str());
        return false;
    }

    if (!MoveFileExW(configTemp.c_str(), configFile.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) ||
        !MoveFileExW(listTemp.c_str(), listFile.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(configTemp.c_str());
        DeleteFileW(listTemp.c_str());
        return false;
    }
    LoadConfig();
    g_configChanged = true;
    if (g_processEvent) SetEvent(g_processEvent);
    if (loggingJustEnabled) {
        Log(L"INFO", L"[SYSTEM] Logging enabled. Log file: " + (std::filesystem::path(g_dataDir) / L"EnergyStar.log").wstring());
    }
    if (IsLoggingEnabled()) {
        PowerMode mode{};
        DWORD grace = 0;
        DWORD delay = 0;
        DWORD excl = 0;
        bool expTimer = false;
        bool expMem = false;
        bool expAudio = false;
        {
            std::lock_guard guard(g_lock);
            mode = g_config.mode;
            grace = g_config.startupGraceSec;
            delay = g_config.throttleDelaySec;
            excl = g_config.exclusionCount;
            expTimer = g_config.expTimerCoalescing != 0;
            expMem = g_config.expMemoryPriority != 0;
            expAudio = g_config.expAudioProtection != 0;
        }
        Log(L"INFO", L"[CONFIG] Applied settings: mode=" + std::wstring(PowerModeName(mode)) +
            L", startup_grace=" + std::to_wstring(grace) + L"s" +
            L", throttle_delay=" + std::to_wstring(delay) + L"s" +
            L", whitelist=" + std::to_wstring(excl) + L" path(s).");
        Log(L"INFO", L"[EXPERIMENTAL] Feature states: timer_coalescing=" + std::wstring(expTimer ? L"on" : L"off") +
            L", memory_priority=" + (expMem ? L"on" : L"off") +
            L", audio_protection=" + (expAudio ? L"on" : L"off") + L".");
    }
    return true;
}

DWORD WINAPI PipeThread(void*) {
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;IU)", SDDL_REVISION_1, &descriptor, nullptr)) return 1;
    SECURITY_ATTRIBUTES attributes{ sizeof(attributes), descriptor, FALSE };
    HANDLE ioEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ioEvent) {
        LocalFree(descriptor);
        return 1;
    }

    // Create a single persistent pipe instance with FILE_FLAG_FIRST_PIPE_INSTANCE and
    // nMaxInstances = 1 to prevent named-pipe squatting and eliminate connection gaps between requests.
    HANDLE pipe = INVALID_HANDLE_VALUE;
    while (WaitForSingleObject(g_stopEvent, 0) != WAIT_OBJECT_0) {
        pipe = CreateNamedPipeW(kPipeName,
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            1, sizeof(PipeMessage), sizeof(PipeMessage), 1000, descriptor ? &attributes : nullptr);
        if (pipe != INVALID_HANDLE_VALUE) break;
        if (WaitForSingleObject(g_stopEvent, 500) == WAIT_OBJECT_0) break;
    }
    if (pipe == INVALID_HANDLE_VALUE) {
        CloseHandle(ioEvent);
        if (descriptor) LocalFree(descriptor);
        return 1;
    }

    while (WaitForSingleObject(g_stopEvent, 0) != WAIT_OBJECT_0) {
        OVERLAPPED connectOv{};
        connectOv.hEvent = ioEvent;
        ResetEvent(ioEvent);
        BOOL connected = ConnectNamedPipe(pipe, &connectOv);
        if (!connected) {
            const DWORD err = GetLastError();
            if (err == ERROR_PIPE_CONNECTED) {
                connected = TRUE;
            } else if (err == ERROR_IO_PENDING) {
                HANDLE waits[2] = { g_stopEvent, ioEvent };
                const DWORD waitRes = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
                if (waitRes == WAIT_OBJECT_0 + 1) {
                    DWORD transferred = 0;
                    connected = GetOverlappedResult(pipe, &connectOv, &transferred, FALSE);
                } else {
                    CancelIoEx(pipe, &connectOv);
                    DWORD transferred = 0;
                    GetOverlappedResult(pipe, &connectOv, &transferred, TRUE);
                }
            }
        }

        if (connected && WaitForSingleObject(g_stopEvent, 0) != WAIT_OBJECT_0) {
            try {
                PipeMessage request{}, response{};
                DWORD bytes = 0;
                bool valid = energystar::core::PipeReadMessage(
                    pipe, &request, sizeof(request), g_stopEvent, ioEvent, 2000, bytes) &&
                    bytes >= kHeaderSize && request.magic == kProtocolMagic;
                if (valid) {
                    if (request.action == PipeAction::Configure) {
                        valid = (bytes == sizeof(request));
                    } else {
                        valid = (bytes == kHeaderSize);
                    }
                }
                if (valid) {
                    bool saved = true;
                    if (request.action == PipeAction::Configure) saved = SaveConfig(request);
                    else if (request.action == PipeAction::Foreground) {
                        DWORD processSession = 0;
                        if (ProcessIdToSessionId(request.foregroundPid, &processSession) && IsSessionActive(processSession)) {
                            DWORD prevPid = 0;
                            {
                                std::lock_guard guard(g_lock);
                                auto it = g_foregroundPids.find(processSession);
                                if (it != g_foregroundPids.end()) prevPid = it->second;
                                g_foregroundPids[processSession] = request.foregroundPid;
                                g_previousForegroundPids[processSession].insert(prevPid);
                            }
                            if (prevPid != request.foregroundPid) {
                                SetEvent(g_foregroundEvent);
                                if (IsLoggingEnabled()) {
                                    try {
                                        if (prevPid != 0) {
                                            Log(L"INFO", L"[APP] Foreground changed: leaving " + GetProcessName(prevPid) + L" (PID " + std::to_wstring(prevPid) + L").");
                                        }
                                        Log(L"INFO", L"[APP] Foreground: boosting " + GetProcessName(request.foregroundPid) + L" (PID " + std::to_wstring(request.foregroundPid) + L").");
                                    } catch (...) {
                                    }
                                }
                            }
                        }
                    } else if (request.action == PipeAction::AudioPids) {
                        const DWORD sessionId = request.audioSessionId;
                        if (sessionId != 0 && IsSessionActive(sessionId)) {
                            std::unordered_set<DWORD> nextPids;
                            const DWORD count = std::min<DWORD>(request.audioPidCount, kMaxAudioPids);
                            for (DWORD i = 0; i < count; ++i) {
                                const DWORD candidatePid = request.audioPids[i];
                                DWORD pidSession = 0;
                                if (candidatePid != 0 && ProcessIdToSessionId(candidatePid, &pidSession) && pidSession == sessionId) {
                                    nextPids.insert(candidatePid);
                                }
                            }
                            std::vector<DWORD> added;
                            std::vector<DWORD> removed;
                            {
                                std::lock_guard guard(g_lock);
                                auto& currentSet = g_audioPids[sessionId];
                                for (DWORD pid : nextPids) {
                                    if (!currentSet.contains(pid)) added.push_back(pid);
                                }
                                for (DWORD pid : currentSet) {
                                    if (!nextPids.contains(pid)) removed.push_back(pid);
                                }
                                currentSet = std::move(nextPids);
                            }
                            if (g_expAudioProtection.load() && (!added.empty() || !removed.empty())) {
                                if (g_processEvent) SetEvent(g_processEvent);
                                if (IsLoggingEnabled()) {
                                    try {
                                        for (DWORD pid : added) {
                                            Log(L"INFO", L"[EXPERIMENTAL] Audio session active: exempting " +
                                                GetProcessName(pid) + L" (PID " + std::to_wstring(pid) + L").");
                                        }
                                        for (DWORD pid : removed) {
                                            Log(L"INFO", L"[EXPERIMENTAL] Audio session ended: PID " +
                                                std::to_wstring(pid) + L" is now eligible for throttling.");
                                        }
                                    } catch (...) {
                                    }
                                }
                            }
                        }
                    }
                    {
                        std::lock_guard guard(g_lock);
                        response = g_config;
                    }
                    SYSTEM_POWER_STATUS power{};
                    GetSystemPowerStatus(&power);
                    const bool hasBattery = HasSystemBattery();
                    response.onBattery = (power.ACLineStatus == 0 && hasBattery);
                    response.enabled = response.mode == PowerMode::AlwaysOn || (response.mode == PowerMode::Automatic && response.onBattery);
                    response.processCount = g_managedCount.load();
                    response.foregroundPid = saved ? 1 : 0;
                    DWORD responseSize = (request.action == PipeAction::Foreground || request.action == PipeAction::AudioPids)
                        ? kHeaderSize : sizeof(response);
                    energystar::core::PipeWriteMessage(pipe, &response, responseSize, g_stopEvent, ioEvent, 2000);
                }
            } catch (...) {
            }
            FlushFileBuffers(pipe);
            DisconnectNamedPipe(pipe);
        }
    }

    CloseHandle(pipe);
    CloseHandle(ioEvent);
    if (descriptor) LocalFree(descriptor);
    return 0;
}

void WINAPI ProcessTraceEvent(PEVENT_RECORD eventRecord) {
    // When startup grace is enabled, newly started processes cannot be throttled immediately anyway,
    // so skip waking ScanProcesses() on every ProcessStart and let the periodic scan handle them.
    if (g_startupGraceSec.load() > 0) return;
    if (eventRecord && eventRecord->EventHeader.EventDescriptor.Id == 1 && g_processEvent) {
        std::lock_guard guard(g_traceDebounceLock);
        if (energystar::core::ShouldProcessDebouncedEvent(
                GetTickCount64(), g_lastProcessEventMs, energystar::core::kDefaultProcessEventDebounceMs)) {
            SetEvent(g_processEvent);
        }
    }
}

DWORD WINAPI ProcessTraceThread(void*) {
    EVENT_TRACE_LOGFILEW logFile{};
    logFile.LoggerName = const_cast<LPWSTR>(kProcessTraceSession);
    logFile.ProcessTraceMode = PROCESS_TRACE_MODE_REAL_TIME | PROCESS_TRACE_MODE_EVENT_RECORD;
    logFile.EventRecordCallback = ProcessTraceEvent;
    TRACEHANDLE trace = OpenTraceW(&logFile);
    if (trace == INVALID_PROCESSTRACE_HANDLE) return 1;
    ProcessTrace(&trace, 1, nullptr, nullptr);
    CloseTrace(trace);
    return 0;
}

EVENT_TRACE_PROPERTIES* InitProcessTraceProperties(std::vector<BYTE>& buffer) {
    ZeroMemory(buffer.data(), buffer.size());
    auto* properties = reinterpret_cast<EVENT_TRACE_PROPERTIES*>(buffer.data());
    properties->Wnode.BufferSize = static_cast<ULONG>(buffer.size());
    properties->Wnode.Flags = WNODE_FLAG_TRACED_GUID;
    properties->Wnode.ClientContext = 1;
    properties->LogFileMode = EVENT_TRACE_REAL_TIME_MODE;
    properties->LoggerNameOffset = static_cast<ULONG>(sizeof(EVENT_TRACE_PROPERTIES));
    properties->BufferSize = 64;
    properties->MinimumBuffers = 4;
    properties->MaximumBuffers = 16;
    properties->FlushTimer = 1;
    return properties;
}

void StopProcessTrace() {
    if (g_traceSession) {
        std::vector<BYTE> buffer(sizeof(EVENT_TRACE_PROPERTIES) + sizeof(kProcessTraceSession));
        auto* properties = InitProcessTraceProperties(buffer);
        ControlTraceW(g_traceSession, kProcessTraceSession, properties, EVENT_TRACE_CONTROL_STOP);
        g_traceSession = 0;
    }
    if (g_traceThread) {
        WaitForSingleObject(g_traceThread, 2000);
        CloseHandle(g_traceThread);
        g_traceThread = nullptr;
    }
}

bool EnableSystemProfilePrivilege() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) return false;
    LUID luid{};
    bool ok = LookupPrivilegeValueW(nullptr, SE_SYSTEM_PROFILE_NAME, &luid) != FALSE;
    if (ok) {
        TOKEN_PRIVILEGES privileges{};
        privileges.PrivilegeCount = 1;
        privileges.Privileges[0].Luid = luid;
        privileges.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        SetLastError(ERROR_SUCCESS);
        ok = AdjustTokenPrivileges(token, FALSE, &privileges, 0, nullptr, nullptr) != FALSE &&
            GetLastError() == ERROR_SUCCESS;
    }
    CloseHandle(token);
    return ok;
}

bool StartProcessTrace() {
    EnableSystemProfilePrivilege();
    std::vector<BYTE> buffer(sizeof(EVENT_TRACE_PROPERTIES) + sizeof(kProcessTraceSession));
    auto* properties = InitProcessTraceProperties(buffer);
    ControlTraceW(0, kProcessTraceSession, properties, EVENT_TRACE_CONTROL_STOP);
    properties = InitProcessTraceProperties(buffer);

    TRACEHANDLE session = 0;
    const ULONG startStatus = StartTraceW(&session, kProcessTraceSession, properties);
    if (startStatus != ERROR_SUCCESS) {
        try {
            Log(L"WARN", L"StartTrace failed: " + std::to_wstring(startStatus), true);
        } catch (...) {
        }
        return false;
    }
    g_traceSession = session;
    const ULONG enableStatus = EnableTraceEx2(session, &kProcessProviderGuid, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
        TRACE_LEVEL_INFORMATION, 0x10, 0, 0, nullptr);
    if (enableStatus != ERROR_SUCCESS) {
        try {
            Log(L"WARN", L"EnableTraceEx2 failed: " + std::to_wstring(enableStatus), true);
        } catch (...) {
        }
        StopProcessTrace();
        return false;
    }
    g_traceThread = CreateThread(nullptr, 0, ProcessTraceThread, nullptr, 0, nullptr);
    if (!g_traceThread) {
        StopProcessTrace();
        return false;
    }
    return true;
}

bool AgentRunning(DWORD sessionId) {
    const std::wstring mutexName = L"Global\\EnergyStar.Agent." + std::to_wstring(sessionId);
    HANDLE mutex = OpenMutexW(SYNCHRONIZE, FALSE, mutexName.c_str());
    if (!mutex) return false;
    CloseHandle(mutex);
    return true;
}

void LaunchAgents() {
    for (DWORD sessionId : GetActiveSessions()) {
        if (AgentRunning(sessionId)) continue;
        auto old = g_agents.find(sessionId);
        if (old != g_agents.end()) {
            if (WaitForSingleObject(old->second, 0) == WAIT_TIMEOUT) continue;
            CloseHandle(old->second);
            g_agents.erase(old);
        }
        HANDLE token = nullptr, primary = nullptr;
        if (!WTSQueryUserToken(sessionId, &token)) continue;
        if (DuplicateTokenEx(token, MAXIMUM_ALLOWED, nullptr, SecurityImpersonation, TokenPrimary, &primary)) {
            wchar_t module[MAX_PATH]{}; GetModuleFileNameW(nullptr, module, MAX_PATH);
            std::wstring commandLine = L"\"" + std::wstring(module) + L"\" --agent";
            STARTUPINFOW startup{ sizeof(startup) };
            startup.lpDesktop = const_cast<LPWSTR>(L"winsta0\\default");
            PROCESS_INFORMATION process{};
            LPVOID environment = nullptr;
            CreateEnvironmentBlock(&environment, primary, FALSE);
            if (CreateProcessAsUserW(primary, module, commandLine.data(), nullptr, nullptr, FALSE,
                    CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW, environment, nullptr, &startup, &process)) {
                CloseHandle(process.hThread);
                if (g_jobObject) AssignProcessToJobObject(g_jobObject, process.hProcess);
                g_agents[sessionId] = process.hProcess;
            }
            if (environment) DestroyEnvironmentBlock(environment);
            CloseHandle(primary);
        }
        CloseHandle(token);
    }
}

void WINAPI ServiceControl(DWORD control) {
    if (control == SERVICE_CONTROL_STOP || control == SERVICE_CONTROL_SHUTDOWN) {
        g_status.dwControlsAccepted = 0;
        g_status.dwCurrentState = SERVICE_STOP_PENDING;
        SetServiceStatus(g_statusHandle, &g_status);
        SetEvent(g_stopEvent);
    }
}

void WINAPI ServiceMain(DWORD, wchar_t**) {
    g_statusHandle = RegisterServiceCtrlHandlerW(L"EnergyStarService", ServiceControl);
    if (!g_statusHandle) return;
    g_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_status.dwCurrentState = SERVICE_START_PENDING;
    SetServiceStatus(g_statusHandle, &g_status);
    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_foregroundEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_processEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_jobObject = CreateJobObjectW(nullptr, nullptr);
    if (g_jobObject) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limitInfo{};
        limitInfo.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(g_jobObject, JobObjectExtendedLimitInformation, &limitInfo, sizeof(limitInfo));
    }
    g_dataDir = GetDataDirectory();
    wchar_t winDirBuf[MAX_PATH]{};
    const UINT winDirLen = GetWindowsDirectoryW(winDirBuf, MAX_PATH);
    g_windowsDir = (winDirLen > 0 && winDirLen < MAX_PATH) ? std::wstring(winDirBuf, winDirLen) : L"C:\\Windows";
    g_logicalCpuCount = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    if (g_logicalCpuCount == 0) {
        SYSTEM_INFO sysInfo{};
        GetSystemInfo(&sysInfo);
        g_logicalCpuCount = sysInfo.dwNumberOfProcessors > 0 ? sysInfo.dwNumberOfProcessors : 1;
    }
    MigrateLegacySettings();
    try {
        LoadConfig();
    } catch (...) {
        g_config = PipeMessage{};
        g_config.mode = HasSystemBattery() ? PowerMode::Automatic : PowerMode::AlwaysOn;
    }
    if (g_config.logging) {
        Log(L"INFO", L"[SYSTEM] Logging enabled. Log file: " + (std::filesystem::path(g_dataDir) / L"EnergyStar.log").wstring());
    }
    Log(L"INFO", L"[SYSTEM] EnergyStar starting (mode=" + std::wstring(PowerModeName(g_config.mode)) +
        L", startup_grace=" + std::to_wstring(g_config.startupGraceSec) + L"s" +
        L", throttle_delay=" + std::to_wstring(g_config.throttleDelaySec) + L"s" +
        L", whitelist=" + std::to_wstring(g_config.exclusionCount) +
        L", cpus=" + std::to_wstring(g_logicalCpuCount) + L").");
    Log(L"INFO", L"[EXPERIMENTAL] Initial states: timer_coalescing=" +
        std::wstring(g_expTimerCoalescing.load() ? L"on" : L"off") +
        L", memory_priority=" + (g_expMemoryPriority.load() ? L"on" : L"off") +
        L", audio_protection=" + (g_expAudioProtection.load() ? L"on" : L"off") + L".");
    Log(L"INFO", L"[SYSTEM] Foreground event hook registered.");
    try {
        LaunchAgents();
    } catch (...) {
    }
    HANDLE pipeThread = CreateThread(nullptr, 0, PipeThread, nullptr, 0, nullptr);
    try {
        if (!StartProcessTrace()) {
            Log(L"WARN", L"[SYSTEM] Process-start tracing unavailable; using 5s scan.");
        }
    } catch (...) {
    }
    g_status.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN;
    g_status.dwCurrentState = SERVICE_RUNNING; SetServiceStatus(g_statusHandle, &g_status);
    HANDLE events[] = { g_stopEvent, g_foregroundEvent, g_processEvent };
    const DWORD eventCount = g_processEvent ? 3 : 2;
    ULONGLONG lastAgentCheckMs = GetTickCount64();
    DWORD waitResult;
    do {
        const DWORD waitTimeoutMs = g_backgroundSince.empty() ? 5000 : 2000;
        waitResult = WaitForMultipleObjects(eventCount, events, FALSE, waitTimeoutMs);
        if (waitResult == WAIT_OBJECT_0) break;
        const bool foregroundEvent = waitResult == WAIT_OBJECT_0 + 1;
        const ULONGLONG nowMs = GetTickCount64();
        if (nowMs - lastAgentCheckMs >= 5000) {
            lastAgentCheckMs = nowMs;
            try {
                LaunchAgents();
            } catch (...) {
            }
        }
        SYSTEM_POWER_STATUS power{}; GetSystemPowerStatus(&power);
        const bool hasBattery = HasSystemBattery();
        PowerMode mode;
        { std::lock_guard guard(g_lock); mode = g_config.mode; }
        bool enabled = mode == PowerMode::AlwaysOn || (mode == PowerMode::Automatic && power.ACLineStatus == 0 && hasBattery);
        if (g_configChanged.exchange(false)) {
            try {
                std::vector<DWORD> restore;
                const bool timerOn = g_expTimerCoalescing.load();
                const bool memOn = g_expMemoryPriority.load();
                for (auto& [pid, mp] : g_managed) {
                    if (IsExcluded(pid) || (!mp.dynamicService && IsAudiblePid(pid))) {
                        restore.push_back(pid);
                        continue;
                    }
                    if (mp.dynamicService) continue;
                    const bool wantTimerOff = (!timerOn && mp.timerCoalesced);
                    const bool wantTimerOn = (timerOn && !mp.timerCoalesced);
                    const bool wantMemOff = (!memOn && mp.memoryPriorityApplied);
                    const bool wantMemOn = (memOn && !mp.memoryPriorityApplied);
                    if (wantTimerOff || wantTimerOn || wantMemOff || wantMemOn) {
                        HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_SET_INFORMATION, FALSE, pid);
                        if (proc) {
                            FILETIME created{}, exited{}, kernel{}, user{};
                            const bool sameProcess = GetProcessTimes(proc, &created, &exited, &kernel, &user) &&
                                CompareFileTime(&created, &mp.created) == 0;
                            if (sameProcess) {
                                bool changedTimer = false;
                                bool changedMem = false;
                                if (wantTimerOff) {
                                    PROCESS_POWER_THROTTLING_STATE ts{};
                                    ts.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
                                    // Preserve EcoQoS (0x1) while returning IGNORE_TIMER_RESOLUTION (0x4) to OS default.
                                    ts.ControlMask = mp.qosApplied ? PROCESS_POWER_THROTTLING_EXECUTION_SPEED : 0;
                                    ts.StateMask = mp.qosApplied ? PROCESS_POWER_THROTTLING_EXECUTION_SPEED : 0;
                                    if (SetProcessInformation(proc, ProcessPowerThrottling, &ts, sizeof(ts))) {
                                        mp.timerCoalesced = false;
                                        changedTimer = true;
                                    }
                                } else if (wantTimerOn) {
                                    PROCESS_POWER_THROTTLING_STATE ts{};
                                    ts.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
                                    const ULONG flags = (mp.qosApplied ? PROCESS_POWER_THROTTLING_EXECUTION_SPEED : 0) |
                                        PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
                                    ts.ControlMask = flags;
                                    ts.StateMask = flags;
                                    if (SetProcessInformation(proc, ProcessPowerThrottling, &ts, sizeof(ts))) {
                                        mp.timerCoalesced = true;
                                        changedTimer = true;
                                    }
                                }
                                if (wantMemOff) {
                                    MEMORY_PRIORITY_INFORMATION mi{};
                                    mi.MemoryPriority = mp.originalMemoryPriority;
                                    if (SetProcessInformation(proc, ProcessMemoryPriority, &mi, sizeof(mi))) {
                                        mp.memoryPriorityApplied = false;
                                        changedMem = true;
                                    }
                                } else if (wantMemOn) {
                                    MEMORY_PRIORITY_INFORMATION curMem{};
                                    if (GetProcessInformation(proc, ProcessMemoryPriority, &curMem, sizeof(curMem)) &&
                                        curMem.MemoryPriority > MEMORY_PRIORITY_VERY_LOW) {
                                        mp.originalMemoryPriority = curMem.MemoryPriority;
                                        MEMORY_PRIORITY_INFORMATION lowMem{};
                                        lowMem.MemoryPriority = MEMORY_PRIORITY_VERY_LOW;
                                        if (SetProcessInformation(proc, ProcessMemoryPriority, &lowMem, sizeof(lowMem))) {
                                            mp.memoryPriorityApplied = true;
                                            changedMem = true;
                                        }
                                    }
                                }
                                if ((changedTimer || changedMem) && IsLoggingEnabled()) {
                                    Log(L"INFO", L"[EXPERIMENTAL] Live-updated " + GetProcessName(pid) +
                                        L" (PID " + std::to_wstring(pid) +
                                        L", timer_coalesce=" + (mp.timerCoalesced ? L"on" : L"off") +
                                        L", mem_prio=" + (mp.memoryPriorityApplied ? L"VERY_LOW" : L"restored") + L").");
                                }
                            }
                            CloseHandle(proc);
                        }
                    }
                }
                for (DWORD pid : restore) {
                    g_serviceSamples.erase(pid);
                    Restore(pid);
                }
            } catch (...) {
            }
        }
        if (enabled) {
            if (!g_wasActive) {
                g_wasActive = true;
                Log(L"INFO", L"[SYSTEM] Throttling active (mode=" + std::wstring(PowerModeName(mode)) +
                    L", ac=" + (power.ACLineStatus == 0 ? L"battery" : L"plugged") + L").");
            }
            try {
                if (foregroundEvent) {
                    ApplyForegroundChanges();
                } else {
                    ScanProcesses();
                }
            } catch (...) {
            }
        } else {
            const bool transitionedInactive = g_wasActive;
            g_wasActive = false;
            g_scanLogged = false;
            g_backgroundSince.clear();
            g_serviceSamples.clear();
            {
                std::lock_guard guard(g_lock);
                g_previousForegroundPids.clear();
            }
            try {
                std::vector<DWORD> pids;
                for (auto& item : g_managed) pids.push_back(item.first);
                for (DWORD pid : pids) Restore(pid, false);
                if (transitionedInactive || !pids.empty()) {
                    Log(L"INFO", L"[SYSTEM] Throttling paused (mode=" + std::wstring(PowerModeName(mode)) +
                        L", ac=" + (power.ACLineStatus == 0 ? L"battery" : L"plugged") +
                        L"); restored " + std::to_wstring(pids.size()) + L" managed process(es).");
                }
            } catch (...) {
            }
        }
    } while (waitResult != WAIT_OBJECT_0);
    try {
        std::vector<DWORD> pids;
        for (auto& item : g_managed) pids.push_back(item.first);
        for (DWORD pid : pids) Restore(pid, false);
        Log(L"INFO", L"[SYSTEM] EnergyStar stopping; restored " + std::to_wstring(pids.size()) + L" managed process(es).");
    } catch (...) {
    }
    g_serviceSamples.clear();
    for (auto& item : g_agents) { TerminateProcess(item.second, 0); CloseHandle(item.second); }
    g_agents.clear();
    try {
        StopProcessTrace();
    } catch (...) {
    }
    if (pipeThread) { WaitForSingleObject(pipeThread, 2000); CloseHandle(pipeThread); }
    if (g_jobObject) { CloseHandle(g_jobObject); g_jobObject = nullptr; }
    CloseHandle(g_stopEvent);
    CloseHandle(g_foregroundEvent);
    if (g_processEvent) { CloseHandle(g_processEvent); g_processEvent = nullptr; }
    g_status.dwCurrentState = SERVICE_STOPPED; SetServiceStatus(g_statusHandle, &g_status);
}

bool ClearFailureActions(SC_HANDLE service) {
    SC_ACTION action[1] = { { SC_ACTION_NONE, 0 } };
    SERVICE_FAILURE_ACTIONSW failure{ 0, nullptr, nullptr, 1, action };
    const bool actionsCleared = ChangeServiceConfig2W(service, SERVICE_CONFIG_FAILURE_ACTIONS, &failure) != FALSE;
    SERVICE_FAILURE_ACTIONS_FLAG flag{ FALSE };
    const bool flagCleared = ChangeServiceConfig2W(service, SERVICE_CONFIG_FAILURE_ACTIONS_FLAG, &flag) != FALSE;
    return actionsCleared && flagCleared;
}

bool SetFailureActions(SC_HANDLE service) {
    SC_ACTION actions[] = {
        { SC_ACTION_RESTART, 5000 },
        { SC_ACTION_RESTART, 10000 },
        { SC_ACTION_RESTART, 30000 }
    };
    SERVICE_FAILURE_ACTIONSW failure{};
    failure.dwResetPeriod = 86400;
    failure.cActions = ARRAYSIZE(actions);
    failure.lpsaActions = actions;
    const bool actionsSet = ChangeServiceConfig2W(service, SERVICE_CONFIG_FAILURE_ACTIONS, &failure) != FALSE;
    SERVICE_FAILURE_ACTIONS_FLAG flag{ TRUE };
    const bool flagSet = ChangeServiceConfig2W(service, SERVICE_CONFIG_FAILURE_ACTIONS_FLAG, &flag) != FALSE;
    return actionsSet && flagSet;
}

bool SetServicePermissions(SC_HANDLE service) {
    constexpr wchar_t kSddl[] = L"D:(A;;CCLCSWRPWPDTLOCRRC;;;SY)(A;;CCDCLCSWRPWPDTLOCRSDRCWDWO;;;BA)(A;;CCLCSWRPDTLOCRRC;;;IU)(A;;CCLCSWLOCRRC;;;SU)";
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(kSddl, SDDL_REVISION_1, &descriptor, nullptr)) return false;
    const bool ok = SetServiceObjectSecurity(service, DACL_SECURITY_INFORMATION, descriptor) != FALSE;
    LocalFree(descriptor);
    return ok;
}

bool StopServiceHandle(SC_HANDLE service, DWORD timeoutMs) {
    SERVICE_STATUS status{};
    if (!ControlService(service, SERVICE_CONTROL_STOP, &status)) {
        const DWORD error = GetLastError();
        if (error != ERROR_SERVICE_NOT_ACTIVE && error != ERROR_SERVICE_CANNOT_ACCEPT_CTRL) return false;
    }
    for (DWORD waited = 0; waited < timeoutMs; waited += 250) {
        if (!QueryServiceStatus(service, &status)) return false;
        if (status.dwCurrentState == SERVICE_STOPPED) return true;
        Sleep(250);
    }
    return false;
}

bool InstallService() {
    wchar_t path[MAX_PATH]{}; GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring binaryPath = L"\"" + std::wstring(path) + L"\" --service";
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CREATE_SERVICE | SC_MANAGER_CONNECT);
    if (!scm) return false;
    SC_HANDLE service = CreateServiceW(scm, L"EnergyStarService", L"EnergyStar Core", SERVICE_ALL_ACCESS,
        SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, binaryPath.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr);
    if (!service && GetLastError() == ERROR_SERVICE_EXISTS) service = OpenServiceW(scm, L"EnergyStarService", SERVICE_ALL_ACCESS);
    bool ok = service != nullptr;
    if (ok) {
        ok = ChangeServiceConfigW(service, SERVICE_NO_CHANGE, SERVICE_AUTO_START, SERVICE_NO_CHANGE,
            binaryPath.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr, nullptr) != FALSE;
        ok = SetFailureActions(service) && ok;
        ok = SetServicePermissions(service) && ok;
        SERVICE_DESCRIPTIONW description{ const_cast<LPWSTR>(L"Keeps background applications efficient and boosts desktop responsiveness without slowing the active application.") };
        ChangeServiceConfig2W(service, SERVICE_CONFIG_DESCRIPTION, &description);
        SERVICE_STATUS_PROCESS status{};
        DWORD bytes = 0;
        const bool queried = QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO,
            reinterpret_cast<LPBYTE>(&status), sizeof(status), &bytes) != FALSE;
        const bool oldUncontrollableService = queried && status.dwCurrentState != SERVICE_STOPPED &&
            !(status.dwControlsAccepted & SERVICE_ACCEPT_STOP);
        if (ok && !oldUncontrollableService) ok = StopServiceHandle(service, 30000);
        if (ok && !oldUncontrollableService)
            ok = StartServiceW(service, 0, nullptr) != FALSE || GetLastError() == ERROR_SERVICE_ALREADY_RUNNING;
        CloseServiceHandle(service);
    }
    CloseServiceHandle(scm);
    return ok;
}

bool RemoveService() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS);
    if (!scm) return false;
    SC_HANDLE service = OpenServiceW(scm, L"EnergyStarService",
        SERVICE_STOP | DELETE | SERVICE_QUERY_STATUS | SERVICE_CHANGE_CONFIG);
    if (!service) {
        const bool missing = GetLastError() == ERROR_SERVICE_DOES_NOT_EXIST;
        CloseServiceHandle(scm);
        return missing;
    }
    ClearFailureActions(service);
    if (!StopServiceHandle(service, 30000)) {
        CloseServiceHandle(service);
        CloseServiceHandle(scm);
        return false;
    }
    bool deleted = DeleteService(service) != FALSE;
    if (!deleted && GetLastError() == ERROR_SERVICE_MARKED_FOR_DELETE) deleted = true;
    CloseServiceHandle(service);
    CloseServiceHandle(scm);
    return deleted;
}
}

bool InstallEnergyStarService() {
    return InstallService();
}

bool RemoveEnergyStarService() {
    return RemoveService();
}

bool StartEnergyStarService() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return false;
    SC_HANDLE service = OpenServiceW(scm, L"EnergyStarService", SERVICE_START | SERVICE_QUERY_STATUS);
    if (!service) {
        CloseServiceHandle(scm);
        return false;
    }
    SERVICE_STATUS status{};
    if (QueryServiceStatus(service, &status) && status.dwCurrentState == SERVICE_RUNNING) {
        CloseServiceHandle(service);
        CloseServiceHandle(scm);
        return true;
    }
    bool ok = StartServiceW(service, 0, nullptr) != FALSE || GetLastError() == ERROR_SERVICE_ALREADY_RUNNING;
    CloseServiceHandle(service);
    CloseServiceHandle(scm);
    return ok;
}

bool StopEnergyStarService() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return false;
    SC_HANDLE service = OpenServiceW(scm, L"EnergyStarService", SERVICE_STOP | SERVICE_QUERY_STATUS);
    if (!service) {
        CloseServiceHandle(scm);
        return false;
    }
    const bool ok = StopServiceHandle(service, 15000);
    CloseServiceHandle(service);
    CloseServiceHandle(scm);
    return ok;
}

ServiceState QueryEnergyStarServiceState() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return ServiceState::NotInstalled;
    SC_HANDLE service = OpenServiceW(scm, L"EnergyStarService", SERVICE_QUERY_STATUS);
    if (!service) {
        CloseServiceHandle(scm);
        return ServiceState::NotInstalled;
    }
    SERVICE_STATUS status{};
    ServiceState state = ServiceState::NotInstalled;
    if (QueryServiceStatus(service, &status)) {
        switch (status.dwCurrentState) {
        case SERVICE_RUNNING: state = ServiceState::Running; break;
        case SERVICE_STOPPED: state = ServiceState::Stopped; break;
        case SERVICE_START_PENDING: state = ServiceState::Starting; break;
        case SERVICE_STOP_PENDING: state = ServiceState::Stopping; break;
        default: state = ServiceState::Stopped; break;
        }
    }
    CloseServiceHandle(service);
    CloseServiceHandle(scm);
    return state;
}

int RunServiceProcess(const wchar_t* commandLine) {
    if (commandLine && _wcsicmp(commandLine, L"--install") == 0) return InstallEnergyStarService() ? 0 : 1;
    if (commandLine && _wcsicmp(commandLine, L"--uninstall") == 0) return RemoveEnergyStarService() ? 0 : 1;
    SERVICE_TABLE_ENTRYW table[] = { { const_cast<LPWSTR>(L"EnergyStarService"), ServiceMain }, { nullptr, nullptr } };
    return StartServiceCtrlDispatcherW(table) ? 0 : 1;
}
