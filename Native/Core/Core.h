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

// Extracts the filename portion after the last backslash or forward slash.
const wchar_t* ExtractFileName(const wchar_t* path);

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

// Parses EnergyStar.conf (UTF-8, LF or CRLF, optional UTF-8 BOM).
void ParseConfigText(std::string_view utf8Content, bool hasBattery, PowerMode& mode, DWORD& logging,
    DWORD& startupGraceSec, DWORD& throttleDelaySec);

// Formats EnergyStar.conf as UTF-8.
std::string FormatConfigText(PowerMode mode, DWORD logging, bool hasBattery,
    DWORD startupGraceSec, DWORD throttleDelaySec);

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
