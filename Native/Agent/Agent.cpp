#include <windows.h>
#include <sddl.h>
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <algorithm>
#include <string>
#include <vector>
#include "../Shared/Protocol.h"

namespace {
constexpr UINT kAudioPollIntervalMs = 2000;

template <typename T>
class ComPtr {
public:
    ComPtr() = default;
    ~ComPtr() { Reset(); }
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;
    void Reset() {
        if (ptr_) {
            ptr_->Release();
            ptr_ = nullptr;
        }
    }
    T** Put() {
        Reset();
        return &ptr_;
    }
    T* Get() const { return ptr_; }
    T* operator->() const { return ptr_; }
    explicit operator bool() const { return ptr_ != nullptr; }
private:
    T* ptr_ = nullptr;
};

DWORD g_agentSessionId = 0;
std::vector<DWORD> g_lastAudioPids;
bool g_audioProtectionEnabled = false;
UINT g_idleFlagCheckTicks = 0;

void UpdateAudioProtectionState(bool enabled) {
    if (g_audioProtectionEnabled && !enabled) {
        g_lastAudioPids.clear();
    }
    g_audioProtectionEnabled = enabled;
}

void QueryAudioProtectionFlag() {
    HANDLE pipe = CreateFileW(kPipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (pipe == INVALID_HANDLE_VALUE) return;
    PipeMessage message{};
    message.action = PipeAction::Status;
    DWORD written = 0, read = 0;
    const BOOL ok = WriteFile(pipe, &message, kHeaderSize, &written, nullptr) && written == kHeaderSize &&
        ReadFile(pipe, &message, sizeof(message), &read, nullptr) && read == sizeof(message);
    CloseHandle(pipe);
    if (ok && message.magic == kProtocolMagic) {
        UpdateAudioProtectionState(message.expAudioProtection != 0);
    }
}

void CollectActiveAudioPidsForRole(IMMDeviceEnumerator* enumerator, ERole role, std::vector<DWORD>& pids) {
    ComPtr<IMMDevice> device;
    if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, role, device.Put())) || !device) return;
    ComPtr<IAudioSessionManager2> manager;
    if (FAILED(device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
            reinterpret_cast<void**>(manager.Put()))) || !manager) return;
    ComPtr<IAudioSessionEnumerator> sessions;
    if (FAILED(manager->GetSessionEnumerator(sessions.Put())) || !sessions) return;
    int count = 0;
    if (FAILED(sessions->GetCount(&count)) || count <= 0) return;
    for (int i = 0; i < count; ++i) {
        ComPtr<IAudioSessionControl> control;
        if (FAILED(sessions->GetSession(i, control.Put())) || !control) continue;
        AudioSessionState state = AudioSessionStateInactive;
        if (FAILED(control->GetState(&state)) || state != AudioSessionStateActive) continue;
        ComPtr<IAudioSessionControl2> control2;
        if (FAILED(control->QueryInterface(__uuidof(IAudioSessionControl2),
                reinterpret_cast<void**>(control2.Put()))) || !control2) continue;
        DWORD pid = 0;
        if (SUCCEEDED(control2->GetProcessId(&pid)) && pid != 0) {
            pids.push_back(pid);
        }
    }
}

std::vector<DWORD> QueryActiveAudioPids() {
    std::vector<DWORD> pids;
    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
            __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(enumerator.Put()))) || !enumerator) {
        return pids;
    }
    CollectActiveAudioPidsForRole(enumerator.Get(), eMultimedia, pids);
    CollectActiveAudioPidsForRole(enumerator.Get(), eCommunications, pids);
    std::sort(pids.begin(), pids.end());
    pids.erase(std::unique(pids.begin(), pids.end()), pids.end());
    if (pids.size() > kMaxAudioPids) pids.resize(kMaxAudioPids);
    return pids;
}

DWORD SendAudioPids(const std::vector<DWORD>& pids) {
    for (int attempt = 0; attempt < 2; ++attempt) {
        HANDLE pipe = CreateFileW(kPipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (pipe == INVALID_HANDLE_VALUE) {
            const DWORD error = GetLastError();
            if (error == ERROR_PIPE_BUSY && WaitNamedPipeW(kPipeName, 200)) continue;
            return error;
        }
        PipeMessage request{};
        request.action = PipeAction::AudioPids;
        request.audioSessionId = g_agentSessionId;
        request.audioPidCount = static_cast<DWORD>(std::min<size_t>(pids.size(), kMaxAudioPids));
        for (DWORD i = 0; i < request.audioPidCount; ++i) {
            request.audioPids[i] = pids[i];
        }
        DWORD written = 0, read = 0;
        BOOL ok = WriteFile(pipe, &request, kHeaderSize, &written, nullptr) && written == kHeaderSize &&
            ReadFile(pipe, &request, kHeaderSize, &read, nullptr) && read == kHeaderSize;
        const DWORD error = ok ? ERROR_SUCCESS : GetLastError();
        CloseHandle(pipe);
        if (ok) {
            if (request.magic == kProtocolMagic) {
                UpdateAudioProtectionState(request.expAudioProtection != 0);
            }
            return ERROR_SUCCESS;
        }
        if (error != ERROR_PIPE_BUSY && error != ERROR_PIPE_NOT_CONNECTED) return error;
    }
    return ERROR_PIPE_BUSY;
}

void CALLBACK AudioPollTimer(HWND, UINT, UINT_PTR, DWORD) {
    if (!g_audioProtectionEnabled) {
        // Avoid COM/WASAPI polling overhead when audio protection is disabled;
        // refresh the feature flag every 10 seconds in case it was toggled without a window switch.
        if (++g_idleFlagCheckTicks < 5) return;
        g_idleFlagCheckTicks = 0;
        QueryAudioProtectionFlag();
        if (!g_audioProtectionEnabled) return;
    }
    g_idleFlagCheckTicks = 0;
    auto current = QueryActiveAudioPids();
    if (current != g_lastAudioPids) {
        if (SendAudioPids(current) == ERROR_SUCCESS) {
            g_lastAudioPids = std::move(current);
        }
    }
}

struct ChildWindowProcess { DWORD hostPid{}; DWORD appPid{}; };

BOOL CALLBACK FindChildProcess(HWND window, LPARAM parameter) {
    auto* result = reinterpret_cast<ChildWindowProcess*>(parameter);
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    if (pid && pid != result->hostPid) {
        result->appPid = pid;
        return FALSE;
    }
    return TRUE;
}

DWORD GetForegroundProcess(HWND window) {
    DWORD pid = 0;
    if (!window) return 0;
    GetWindowThreadProcessId(window, &pid);
    if (!pid) return 0;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return pid;
    wchar_t image[MAX_PATH]{};
    DWORD length = MAX_PATH;
    bool frameHost = QueryFullProcessImageNameW(process, 0, image, &length) &&
        _wcsicmp(wcsrchr(image, L'\\') ? wcsrchr(image, L'\\') + 1 : image, L"ApplicationFrameHost.exe") == 0;
    CloseHandle(process);
    if (frameHost) {
        ChildWindowProcess child{ pid, 0 };
        EnumChildWindows(window, FindChildProcess, reinterpret_cast<LPARAM>(&child));
        if (child.appPid) pid = child.appPid;
    }
    return pid;
}

DWORD SendForeground(DWORD pid) {
    for (int attempt = 0; attempt < 3; ++attempt) {
        HANDLE pipe = CreateFileW(kPipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (pipe == INVALID_HANDLE_VALUE) {
            const DWORD error = GetLastError();
            if (error == ERROR_PIPE_BUSY && WaitNamedPipeW(kPipeName, 250)) continue;
            return error;
        }
        PipeMessage request{};
        request.action = PipeAction::Foreground;
        request.foregroundPid = pid;
        DWORD written = 0, read = 0;
        BOOL ok = WriteFile(pipe, &request, kHeaderSize, &written, nullptr) && written == kHeaderSize &&
            ReadFile(pipe, &request, kHeaderSize, &read, nullptr) && read == kHeaderSize;
        const DWORD error = ok ? ERROR_SUCCESS : GetLastError();
        CloseHandle(pipe);
        if (ok) {
            if (request.magic == kProtocolMagic) {
                UpdateAudioProtectionState(request.expAudioProtection != 0);
            }
            return ERROR_SUCCESS;
        }
        if (error != ERROR_PIPE_BUSY && error != ERROR_PIPE_NOT_CONNECTED) return error;
    }
    return ERROR_PIPE_BUSY;
}

void CALLBACK ForegroundChanged(HWINEVENTHOOK, DWORD, HWND window, LONG, LONG, DWORD, DWORD) {
    HWND target = window ? window : GetForegroundWindow();
    DWORD pid = GetForegroundProcess(target);
    if (pid) SendForeground(pid);
}
}

int RunAgentProcess() {
    DWORD sessionId = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &sessionId);
    g_agentSessionId = sessionId;
    const std::wstring mutexName = L"Global\\EnergyStar.Agent." + std::to_wstring(sessionId);
    SECURITY_ATTRIBUTES attributes{ sizeof(attributes), nullptr, FALSE };
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;SY)(A;;GA;;;OW)",
            SDDL_REVISION_1, &descriptor, nullptr)) attributes.lpSecurityDescriptor = descriptor;
    HANDLE mutex = CreateMutexW(attributes.lpSecurityDescriptor ? &attributes : nullptr, TRUE, mutexName.c_str());
    if (descriptor) LocalFree(descriptor);
    if (!mutex || GetLastError() == ERROR_ALREADY_EXISTS) { if (mutex) CloseHandle(mutex); return 0; }
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    HWINEVENTHOOK fgHook = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr,
        ForegroundChanged, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    if (!fgHook) {
        if (SUCCEEDED(comHr)) CoUninitialize();
        CloseHandle(mutex);
        return 1;
    }
    // Also listen for unminimize events, since restoring a minimized window does not always emit EVENT_SYSTEM_FOREGROUND.
    HWINEVENTHOOK restoreHook = SetWinEventHook(EVENT_SYSTEM_MINIMIZEEND, EVENT_SYSTEM_MINIMIZEEND, nullptr,
        ForegroundChanged, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    const UINT_PTR audioTimer = SetTimer(nullptr, 0, kAudioPollIntervalMs, AudioPollTimer);
    HWND foreground = GetForegroundWindow();
    DWORD initialPid = GetForegroundProcess(foreground);
    if (initialPid) {
        for (int attempt = 0; attempt < 5; ++attempt) {
            if (SendForeground(initialPid) == ERROR_SUCCESS) break;
            Sleep(200);
        }
    }
    if (g_audioProtectionEnabled) {
        auto initialAudio = QueryActiveAudioPids();
        if (!initialAudio.empty() && SendAudioPids(initialAudio) == ERROR_SUCCESS) {
            g_lastAudioPids = std::move(initialAudio);
        }
    }
    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    if (audioTimer) KillTimer(nullptr, audioTimer);
    if (restoreHook) UnhookWinEvent(restoreHook);
    UnhookWinEvent(fgHook);
    if (SUCCEEDED(comHr)) CoUninitialize();
    CloseHandle(mutex);
    return 0;
}
