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
#include "../Shared/Protocol.h"
#include "../App.h"

#pragma comment(lib, "Advapi32.lib")
#pragma comment(lib, "Wtsapi32.lib")
#pragma comment(lib, "Userenv.lib")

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
};
std::unordered_map<DWORD, ManagedProcess> g_managed;
std::unordered_map<DWORD, HANDLE> g_agents;
HANDLE g_jobObject{};
std::atomic<DWORD> g_managedCount{};
std::atomic<bool> g_configChanged{};
std::wstring g_dataDir;
std::unordered_map<DWORD, DWORD> g_foregroundPids;
std::unordered_map<DWORD, DWORD> g_previousForegroundPids;
bool g_scanLogged = false;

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
        std::wofstream log(std::filesystem::path(g_dataDir) / L"EnergyStar.log", std::ios::app);
        if (log) {
            log << timeBuf << L" [" << level << L"] " << text << L"\n";
            log.flush();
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
        std::lock_guard guard(g_lock);
        excluded = false;
        for (DWORD i = 0; i < g_config.exclusionCount; ++i)
            if (_wcsicmp(image, g_config.exclusions[i]) == 0) excluded = true;
        const wchar_t* name = wcsrchr(image, L'\\');
        name = name ? name + 1 : image;
        static const wchar_t* bypass[] = {
            L"EnergyStar.exe", L"EnergyStar.Service.exe", L"EnergyStar.Agent.exe",
            L"explorer.exe", L"dwm.exe", L"taskmgr.exe", L"procmon.exe", L"procmon64.exe",
            L"msedge.exe", L"WebViewHost.exe", L"ApplicationFrameHost.exe", L"Widgets.exe",
            L"ShellExperienceHost.exe", L"StartMenuExperienceHost.exe", L"SearchHost.exe",
            L"sihost.exe", L"fontdrvhost.exe", L"LockApp.exe", L"TabTip.exe", L"ChsIME.exe",
            L"ctfmon.exe", L"csrss.exe", L"smss.exe", L"svchost.exe", L"WUDFRd.exe",
            L"firefox.exe"
        };
        for (auto item : bypass) if (_wcsicmp(name, item) == 0) excluded = true;
    }
    CloseHandle(process);
    return excluded;
}

bool PreferBelowNormalPriority(HANDLE process) {
    wchar_t image[MAX_PATH]{};
    DWORD size = MAX_PATH;
    if (!QueryFullProcessImageNameW(process, 0, image, &size)) return false;
    const wchar_t* name = wcsrchr(image, L'\\');
    name = name ? name + 1 : image;
    static const wchar_t* critical[] = {
        L"RuntimeBroker.exe", L"taskhostw.exe", L"ShellHost.exe", L"TextInputHost.exe",
        L"dllhost.exe", L"audiodg.exe", L"RtkAudUService64.exe",
        L"Nahimic3.exe", L"NahimicAPO4Volume.exe", L"NahimicNotifSys.exe",
        L"NahimicSvc32.exe", L"NahimicSvc64.exe",
        L"igfxEM.exe", L"IGCC.exe", L"IGCCTray.exe"
    };
    for (auto item : critical) {
        if (_wcsicmp(name, item) == 0) return true;
    }
    return false;
}

void Restore(DWORD pid, bool logRestore = true, bool boost = false) {
    auto it = g_managed.find(pid);
    if (it == g_managed.end()) return;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_SET_INFORMATION, FALSE, pid);
    if (!process) return;
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(process, &created, &exited, &kernel, &user) ||
        CompareFileTime(&created, &it->second.created) != 0) {
        CloseHandle(process);
        g_managed.erase(it);
        g_managedCount = static_cast<DWORD>(g_managed.size());
        return;
    }
    BOOL qosRestored = TRUE;
    if (it->second.qosApplied) {
        PROCESS_POWER_THROTTLING_STATE state{};
        state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
        state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
        state.StateMask = 0;
        qosRestored = SetProcessInformation(process, ProcessPowerThrottling, &state, sizeof(state));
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
            Log(L"INFO", (boost ? L"Boosted " : L"Restored ") + GetProcessName(pid) +
                L" (PID " + std::to_wstring(pid) + L").");
        } catch (...) {
        }
    }
    CloseHandle(process);
    if (qosRestored && priorityRestored) {
        g_managed.erase(it);
        g_managedCount = static_cast<DWORD>(g_managed.size());
    }
}

void Throttle(DWORD pid) {
    if (!pid || IsExcluded(pid)) return;
    if (g_managed.contains(pid)) return;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_SET_INFORMATION, FALSE, pid);
    if (!process) return;
    DWORD original = GetPriorityClass(process);
    if (!original) { CloseHandle(process); return; }
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(process, &created, &exited, &kernel, &user)) { CloseHandle(process); return; }
    PROCESS_POWER_THROTTLING_STATE state{};
    state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    state.StateMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    BOOL qosApplied = SetProcessInformation(process, ProcessPowerThrottling, &state, sizeof(state));
    const DWORD backgroundPriority = PreferBelowNormalPriority(process) ? kSafeBackgroundPriority : kEfficiencyPriority;
    BOOL priorityApplied = SetPriorityClass(process, backgroundPriority);
    DWORD prioErr = priorityApplied ? 0 : GetLastError();
    if (priorityApplied || qosApplied) {
        g_managed[pid] = ManagedProcess{ original, created, priorityApplied != FALSE, qosApplied != FALSE };
        g_managedCount = static_cast<DWORD>(g_managed.size());
        if (IsLoggingEnabled()) {
            try {
                std::wstring procName = GetProcessName(pid);
                if (!priorityApplied) {
                    Log(L"WARN", L"SetPriorityClass failed for " + procName + L" (PID " + std::to_wstring(pid) + L", error " + std::to_wstring(prioErr) + L").");
                }
                Log(L"INFO", L"Throttled " + procName + L" (PID " + std::to_wstring(pid) + L").");
            } catch (...) {
            }
        }
    } else {
        PROCESS_POWER_THROTTLING_STATE restore{};
        restore.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
        restore.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
        SetProcessInformation(process, ProcessPowerThrottling, &restore, sizeof(restore));
        if (priorityApplied) SetPriorityClass(process, original);
    }
    CloseHandle(process);
}

void Boost(DWORD pid) {
    if (!pid) return;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_SET_INFORMATION, FALSE, pid);
    if (!process) return;
    PROCESS_POWER_THROTTLING_STATE state{};
    state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    state.StateMask = 0;
    BOOL qosOff = SetProcessInformation(process, ProcessPowerThrottling, &state, sizeof(state));
    BOOL priorityOk = TRUE;
    DWORD priority = GetPriorityClass(process);
    if (priority == IDLE_PRIORITY_CLASS || priority == BELOW_NORMAL_PRIORITY_CLASS) {
        priorityOk = SetPriorityClass(process, NORMAL_PRIORITY_CLASS);
    }
    CloseHandle(process);
    if (qosOff && priorityOk) {
        auto it = g_managed.find(pid);
        if (it != g_managed.end()) {
            g_managed.erase(it);
            g_managedCount = static_cast<DWORD>(g_managed.size());
        }
    }
}

std::unordered_map<DWORD, std::vector<DWORD>> GetProcessTree() {
    std::unordered_map<DWORD, std::vector<DWORD>> children;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return children;
    PROCESSENTRY32W entry{ sizeof(entry) };
    if (Process32FirstW(snapshot, &entry)) do {
        children[entry.th32ParentProcessID].push_back(entry.th32ProcessID);
    } while (Process32NextW(snapshot, &entry));
    CloseHandle(snapshot);
    return children;
}

std::vector<DWORD> GetDescendants(DWORD root, const std::unordered_map<DWORD, std::vector<DWORD>>& children) {
    std::vector<DWORD> result, pending{ root };
    for (size_t i = 0; i < pending.size(); ++i) {
        auto found = children.find(pending[i]);
        if (found == children.end()) continue;
        for (DWORD child : found->second) { result.push_back(child); pending.push_back(child); }
    }
    return result;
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
    if (activeSessions.empty()) return;
    if (!g_scanLogged) {
        g_scanLogged = true;
        Log(L"INFO", L"Scanning user-session processes for background throttling.");
    }
    auto tree = GetProcessTree();
    std::unordered_map<DWORD, DWORD> foreground;
    { std::lock_guard guard(g_lock); foreground = g_foregroundPids; }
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
        for (DWORD child : GetDescendants(pid, tree)) foregroundTree.insert(child);
    }
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return;
    PROCESSENTRY32W entry{ sizeof(entry) };
    if (Process32FirstW(snapshot, &entry)) do {
        DWORD ownerSession = 0;
        if (ProcessIdToSessionId(entry.th32ProcessID, &ownerSession) && activeSessions.contains(ownerSession)) {
            const auto found = foregroundTrees.find(ownerSession);
            if (found == foregroundTrees.end()) {
                if (g_managed.contains(entry.th32ProcessID)) Restore(entry.th32ProcessID, false);
                continue;
            }
            if (found->second.contains(entry.th32ProcessID)) {
                auto itFg = foreground.find(ownerSession);
                if (IsLoggingEnabled() && itFg != foreground.end() && itFg->second != 0 &&
                    entry.th32ProcessID != itFg->second && g_managed.contains(entry.th32ProcessID)) {
                    try {
                        Log(L"INFO", L"Boosted child process " + GetProcessName(entry.th32ProcessID) +
                            L" (PID " + std::to_wstring(entry.th32ProcessID) + L") of PID " +
                            std::to_wstring(itFg->second) + L".");
                    } catch (...) {
                    }
                }
                Restore(entry.th32ProcessID, false, true);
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
        bool sameProcess = GetProcessTimes(process, &created, &exited, &kernel, &user) &&
            CompareFileTime(&created, &it->second.created) == 0;
        CloseHandle(process);
        if (!sameProcess) { it = g_managed.erase(it); g_managedCount = static_cast<DWORD>(g_managed.size()); continue; }
        ++it;
    }
}

void ApplyForegroundChanges() {
    std::unordered_map<DWORD, DWORD> previous;
    {
        std::lock_guard guard(g_lock);
        previous.swap(g_previousForegroundPids);
    }
    if (previous.empty()) return;

    auto tree = GetProcessTree();
    for (const auto& [session, prevPid] : previous) {
        DWORD currentPid = 0;
        {
            std::lock_guard guard(g_lock);
            auto it = g_foregroundPids.find(session);
            if (it != g_foregroundPids.end()) currentPid = it->second;
        }
        if (!currentPid || !IsSessionActive(session) || !AgentRunning(session)) continue;

        std::unordered_set<DWORD> currentTree;
        currentTree.insert(currentPid);
        for (DWORD child : GetDescendants(currentPid, tree)) currentTree.insert(child);
        for (DWORD pid : currentTree) Boost(pid);

        if (!prevPid || prevPid == currentPid) continue;
        std::unordered_set<DWORD> previousTree;
        previousTree.insert(prevPid);
        for (DWORD child : GetDescendants(prevPid, tree)) previousTree.insert(child);
        for (DWORD pid : previousTree) {
            if (!currentTree.contains(pid)) Throttle(pid);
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
    g_config.logging = 0;
    const bool hasBattery = HasSystemBattery();
    g_config.mode = hasBattery ? PowerMode::Automatic : PowerMode::AlwaysOn;
    std::wifstream config(std::filesystem::path(g_dataDir) / L"EnergyStar.conf");
    std::wstring line;
    while (std::getline(config, line)) {
        if (line == L"mode=always") g_config.mode = PowerMode::AlwaysOn;
        else if (line == L"mode=off") g_config.mode = PowerMode::Off;
        else if (line == L"mode=auto") g_config.mode = PowerMode::Automatic;
        else if (line == L"log=on") g_config.logging = 1;
        else if (line == L"log=off") g_config.logging = 0;
    }
    if (!hasBattery && g_config.mode == PowerMode::Automatic) {
        g_config.mode = PowerMode::AlwaysOn;
    }
    g_config.exclusionCount = 0;
    std::wifstream whitelist(std::filesystem::path(g_dataDir) / L"whitelist.conf");
    while (std::getline(whitelist, line) && g_config.exclusionCount < kMaxExclusions) {
        wchar_t full[MAX_PATH]{};
        const DWORD length = GetFullPathNameW(line.c_str(), MAX_PATH, full, nullptr);
        if (length > 0 && length < MAX_PATH && wcsrchr(full, L'.'))
            wcscpy_s(g_config.exclusions[g_config.exclusionCount++], full);
    }
}

bool SaveConfig(const PipeMessage& input) {
    if (input.exclusionCount > kMaxExclusions || input.mode > PowerMode::Off) return false;
    for (DWORD i = 0; i < input.exclusionCount; ++i) {
        const wchar_t* end = static_cast<const wchar_t*>(wmemchr(input.exclusions[i], L'\0', kPathChars));
        if (!end || end == input.exclusions[i] || !wcsrchr(input.exclusions[i], L'\\')) return false;
        const wchar_t* extension = wcsrchr(input.exclusions[i], L'.');
        if (!extension || _wcsicmp(extension, L".exe") != 0) return false;
        wchar_t canonical[MAX_PATH]{};
        const DWORD canonicalLength = GetFullPathNameW(input.exclusions[i], MAX_PATH, canonical, nullptr);
        if (canonicalLength == 0 || canonicalLength >= MAX_PATH) return false;
    }
    bool loggingJustEnabled = false;
    {
        std::lock_guard guard(g_lock);
        loggingJustEnabled = (!g_config.logging && input.logging);
    }
    wchar_t configTemp[MAX_PATH]{}, listTemp[MAX_PATH]{}, configFile[MAX_PATH]{}, listFile[MAX_PATH]{};
    swprintf_s(configFile, L"%s\\EnergyStar.conf", g_dataDir.c_str());
    swprintf_s(listFile, L"%s\\whitelist.conf", g_dataDir.c_str());
    swprintf_s(configTemp, L"%s.tmp", configFile);
    swprintf_s(listTemp, L"%s.tmp", listFile);
    {
        std::wofstream out(configTemp);
        if (!out) return false;
        PowerMode effectiveMode = input.mode;
        if (!HasSystemBattery() && effectiveMode == PowerMode::Automatic) {
            effectiveMode = PowerMode::AlwaysOn;
        }
        out << L"mode=" << (effectiveMode == PowerMode::Off ? L"off" : effectiveMode == PowerMode::AlwaysOn ? L"always" : L"auto") << L"\nlog=" << (input.logging ? L"on" : L"off") << L"\n";
    }
    {
        std::wofstream out(listTemp);
        if (!out) { DeleteFileW(configTemp); return false; }
        for (DWORD i = 0; i < input.exclusionCount; ++i) out << input.exclusions[i] << L"\n";
    }
    if (!MoveFileExW(configTemp, configFile, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) ||
        !MoveFileExW(listTemp, listFile, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return false;
    LoadConfig();
    g_configChanged = true;
    if (loggingJustEnabled) {
        Log(L"INFO", L"Logging enabled. Log file: " + (std::filesystem::path(g_dataDir) / L"EnergyStar.log").wstring());
    }
    return true;
}

DWORD WINAPI PipeThread(void*) {
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;IU)", SDDL_REVISION_1, &descriptor, nullptr)) return 1;
    SECURITY_ATTRIBUTES attributes{ sizeof(attributes), descriptor, FALSE };
    while (WaitForSingleObject(g_stopEvent, 0) != WAIT_OBJECT_0) {
        HANDLE pipe = CreateNamedPipeW(kPipeName, PIPE_ACCESS_DUPLEX, PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            1, sizeof(PipeMessage), sizeof(PipeMessage), 1000, descriptor ? &attributes : nullptr);
        if (pipe == INVALID_HANDLE_VALUE) { Sleep(1000); continue; }
        BOOL connected = ConnectNamedPipe(pipe, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED;
        if (connected) {
            try {
                PipeMessage request{}, response{};
                DWORD bytes = 0;
                BOOL readOk = ReadFile(pipe, &request, kHeaderSize, &bytes, nullptr);
                bool valid = (readOk || GetLastError() == ERROR_MORE_DATA) && bytes == kHeaderSize && request.magic == kProtocolMagic;
                if (valid && request.action == PipeAction::Configure) {
                    DWORD remaining = sizeof(request) - kHeaderSize, received = 0;
                    valid = ReadFile(pipe, reinterpret_cast<BYTE*>(&request) + kHeaderSize, remaining, &received, nullptr) && received == remaining;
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
                                g_previousForegroundPids[processSession] = prevPid;
                            }
                            if (prevPid != request.foregroundPid) {
                                SetEvent(g_foregroundEvent);
                                if (IsLoggingEnabled()) {
                                    try {
                                        if (prevPid != 0) {
                                            Log(L"INFO", L"Foreground changed: throttling " + GetProcessName(prevPid) + L" (PID " + std::to_wstring(prevPid) + L").");
                                        }
                                        Log(L"INFO", L"Foreground: boosting " + GetProcessName(request.foregroundPid) + L" (PID " + std::to_wstring(request.foregroundPid) + L").");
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
                    DWORD responseSize = request.action == PipeAction::Foreground ? kHeaderSize : sizeof(response);
                    WriteFile(pipe, &response, responseSize, &bytes, nullptr);
                }
            } catch (...) {
            }
        }
        FlushFileBuffers(pipe);
        DisconnectNamedPipe(pipe);
        CloseHandle(pipe);
    }
    if (descriptor) LocalFree(descriptor);
    return 0;
}

void WINAPI ProcessTraceEvent(PEVENT_RECORD eventRecord) {
    if (eventRecord && eventRecord->EventHeader.EventDescriptor.Id == 1 && g_processEvent) {
        SetEvent(g_processEvent);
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
            STARTUPINFOW startup{ sizeof(startup) }; PROCESS_INFORMATION process{};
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
    MigrateLegacySettings();
    try {
        LoadConfig();
    } catch (...) {
        g_config = PipeMessage{};
        g_config.mode = HasSystemBattery() ? PowerMode::Automatic : PowerMode::AlwaysOn;
    }
    if (g_config.logging) {
        Log(L"INFO", L"Logging enabled. Log file: " + (std::filesystem::path(g_dataDir) / L"EnergyStar.log").wstring());
    }
    Log(L"INFO", L"EnergyStar starting.");
    Log(L"INFO", L"Foreground event hook registered.");
    try {
        LaunchAgents();
    } catch (...) {
    }
    HANDLE pipeThread = CreateThread(nullptr, 0, PipeThread, nullptr, 0, nullptr);
    try {
        if (!StartProcessTrace()) {
            Log(L"WARN", L"Process-start tracing unavailable; using 5s scan.");
        }
    } catch (...) {
    }
    g_status.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN;
    g_status.dwCurrentState = SERVICE_RUNNING; SetServiceStatus(g_statusHandle, &g_status);
    HANDLE events[] = { g_stopEvent, g_foregroundEvent, g_processEvent };
    const DWORD eventCount = g_processEvent ? 3 : 2;
    DWORD waitResult;
    do {
        waitResult = WaitForMultipleObjects(eventCount, events, FALSE, 5000);
        const bool foregroundEvent = waitResult == WAIT_OBJECT_0 + 1;
        try {
            LaunchAgents();
        } catch (...) {
        }
        SYSTEM_POWER_STATUS power{}; GetSystemPowerStatus(&power);
        const bool hasBattery = HasSystemBattery();
        PowerMode mode;
        { std::lock_guard guard(g_lock); mode = g_config.mode; }
        bool enabled = mode == PowerMode::AlwaysOn || (mode == PowerMode::Automatic && power.ACLineStatus == 0 && hasBattery);
        if (g_configChanged.exchange(false)) {
            try {
                std::vector<DWORD> restore;
                for (const auto& item : g_managed) if (IsExcluded(item.first)) restore.push_back(item.first);
                for (DWORD pid : restore) Restore(pid);
            } catch (...) {
            }
        }
        if (enabled) {
            try {
                if (foregroundEvent) {
                    ApplyForegroundChanges();
                } else {
                    ScanProcesses();
                }
            } catch (...) {
            }
        } else {
            g_scanLogged = false;
            {
                std::lock_guard guard(g_lock);
                g_previousForegroundPids.clear();
            }
            try {
                std::vector<DWORD> pids;
                for (auto& item : g_managed) pids.push_back(item.first);
                for (DWORD pid : pids) Restore(pid);
            } catch (...) {
            }
        }
    } while (waitResult != WAIT_OBJECT_0);
    try {
        std::vector<DWORD> pids;
        for (auto& item : g_managed) pids.push_back(item.first);
        for (DWORD pid : pids) Restore(pid);
    } catch (...) {
    }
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
    SERVICE_STATUS status{};
    bool ok = ControlService(service, SERVICE_CONTROL_STOP, &status) != FALSE || GetLastError() == ERROR_SERVICE_NOT_ACTIVE;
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
