#pragma once
#include <windows.h>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include "../Shared/Protocol.h"

namespace energystar::core {

constexpr ULONGLONG kDefaultLogMaxBytes = 5ULL * 1024ULL * 1024ULL;
constexpr ULONGLONG kDefaultProcessEventDebounceMs = 500ULL;

// Dynamic Session 0 third-party service CPU-spike throttling thresholds (ProBalance-style hysteresis).
constexpr double kServiceSpikeSystemCpuPct = 10.0;   // >= 10% total system CPU
constexpr double kServiceSpikeCoreCpuPct = 50.0;     // OR >= 50% of 1 full logical core
constexpr double kServiceCalmSystemCpuPct = 3.0;     // <= 3% total system CPU
constexpr double kServiceCalmCoreCpuPct = 15.0;      // AND <= 15% of 1 logical core
constexpr DWORD kServiceSpikeConsecutiveScans = 2;   // 2 consecutive scans (~10s) to engage
constexpr DWORD kServiceCalmConsecutiveScans = 3;    // 3 consecutive scans (~15s) to release
constexpr ULONGLONG kMinCpuSampleInterval100ns = 10000000ULL; // 1 second minimum sample window

struct ProcessCpuMetrics {
    double systemPercent = 0.0; // 0..100% across all logical CPUs (matches Task Manager)
    double corePercent = 0.0;   // 0..100*N% relative to 1 logical core (100% = 1 full core)
    bool valid = false;
};

enum class ServiceSpikeDecision {
    None = 0,
    Throttle = 1,
    Restore = 2
};

struct ServiceSpikeState {
    DWORD spikeStreak = 0;
    DWORD calmStreak = 0;
    bool throttled = false;
};

// Extracts the filename portion after the last backslash or forward slash.
const wchar_t* ExtractFileName(const wchar_t* path);

// Returns true if `imagePath` resides inside `windowsDir` (e.g. C:\Windows), case-insensitively.
bool IsWindowsSystemPath(const wchar_t* imagePath, const wchar_t* windowsDir);

// Computes multi-core system CPU% and single-core-equivalent CPU% from two GetProcessTimes samples.
ProcessCpuMetrics ComputeProcessCpuMetrics(
    ULONGLONG prevProcTime100ns, ULONGLONG currProcTime100ns,
    ULONGLONG prevWallTime100ns, ULONGLONG currWallTime100ns,
    DWORD logicalCpuCount);

// Evaluates hysteresis state machine for dynamic Session 0 third-party service throttling.
ServiceSpikeDecision EvaluateServiceSpike(const ProcessCpuMetrics& metrics, ServiceSpikeState& state);

// Returns a human-readable label for a Win32 priority class (e.g. "IDLE", "NORMAL").
const wchar_t* PriorityClassName(DWORD priorityClass);

// Returns true if the process name is in the built-in system/shell/audio/input bypass list.
bool IsBypassProcessName(const wchar_t* processName);

// Returns true if the process name should receive BELOW_NORMAL instead of IDLE priority.
bool PreferBelowNormalPriorityName(const wchar_t* processName);

// Returns true if a foreground process's descendant tree should be boosted together.
// Shell/launcher hosts (such as explorer.exe) return false so clicking Desktop/Taskbar
// does not un-throttle unrelated apps launched from them.
bool ShouldExpandForegroundDescendants(const wchar_t* processName);

// Returns true if the full image path matches the user whitelist or the built-in bypass list.
bool IsPathExcluded(const wchar_t* imagePath, const std::vector<std::wstring>& userExclusions);

// Validates that a whitelist entry is a non-empty absolute .exe path within kPathChars.
bool ValidateWhitelistPath(const wchar_t* path);

// Case-insensitive duplicate check for Windows file paths.
bool HasDuplicatePathIgnoreCase(const std::vector<std::wstring>& list, const std::wstring& candidate);

// Cycle-safe BFS traversal of all descendant PIDs of `root`.
std::vector<DWORD> GetDescendants(DWORD root, const std::unordered_map<DWORD, std::vector<DWORD>>& children);

// UTF-8 <-> UTF-16 conversions using Win32 CP_UTF8.
std::wstring Utf8ToWide(std::string_view utf8);
std::string WideToUtf8(std::wstring_view wide);

// Clamps timing seconds into the valid range [0, kMaxTimingSec].
DWORD ClampTimingSeconds(DWORD seconds);

struct ExperimentalConfig {
    bool timerCoalescing = false;
    bool memoryPriority = false;
    bool audioProtection = false;
};

// Parses EnergyStar.conf (UTF-8, LF or CRLF, optional UTF-8 BOM).
void ParseConfigText(std::string_view utf8Content, bool hasBattery, PowerMode& mode, DWORD& logging,
    DWORD& startupGraceSec, DWORD& throttleDelaySec, ExperimentalConfig* experimental = nullptr);

// Formats EnergyStar.conf as UTF-8.
std::string FormatConfigText(PowerMode mode, DWORD logging, bool hasBattery,
    DWORD startupGraceSec, DWORD throttleDelaySec, const ExperimentalConfig* experimental = nullptr);

// Returns true if a process created at `processCreated100ns` is still within its startup grace period.
bool IsWithinStartupGrace(ULONGLONG processCreated100ns, ULONGLONG now100ns, DWORD startupGraceSec);

// Returns true if a process that left foreground at `backgroundSinceMs` has waited long enough to throttle.
bool IsBackgroundDelayElapsed(ULONGLONG backgroundSinceMs, ULONGLONG nowMs, DWORD throttleDelaySec);

// Parses whitelist.conf (UTF-8, LF or CRLF, optional UTF-8 BOM), deduplicating case-insensitively up to kMaxExclusions.
std::vector<std::wstring> ParseWhitelistText(std::string_view utf8Content);

// Formats whitelist.conf as UTF-8.
std::string FormatWhitelistText(const std::vector<std::wstring>& paths);

// Computes the priority class to apply when boosting a foreground process.
// Returns 0 if the priority should not be changed (e.g., unmanaged process).
DWORD ComputeBoostPriority(DWORD currentPriority, bool isManaged, DWORD savedOriginalPriority);

// Returns true if an event at `nowMs` should be processed given `lastEventMs` and `minIntervalMs`.
// Updates `lastEventMs` when returning true.
bool ShouldProcessDebouncedEvent(ULONGLONG nowMs, ULONGLONG& lastEventMs, ULONGLONG minIntervalMs);

// Returns true when the log file size has reached or exceeded `maxSizeBytes`.
bool ShouldRotateLog(ULONGLONG currentSizeBytes, ULONGLONG maxSizeBytes);

// Reads a single complete message from an overlapped message-mode named pipe.
// Returns true on success and stores the byte count in `outBytes`.
bool PipeReadMessage(HANDLE pipe, void* buffer, DWORD maxSize, HANDLE stopEvent, HANDLE ioEvent, DWORD timeoutMs, DWORD& outBytes);

// Writes a single complete message to an overlapped named pipe.
bool PipeWriteMessage(HANDLE pipe, const void* buffer, DWORD size, HANDLE stopEvent, HANDLE ioEvent, DWORD timeoutMs);

} // namespace energystar::core
