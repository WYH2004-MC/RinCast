#include "input_injector.h"

#include <windows.h>
#include <winsvc.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <set>
#include <vector>

#include "../util.h"
#include "input_ipc.h"

namespace rcs::input {

namespace {

std::mutex g_mutex;
std::set<int> g_buttonsDown;
std::set<unsigned short> g_keysDown;
float g_wheelX = 0, g_wheelY = 0;

// Lazily connects to the SYSTEM input helper (rincast-input-service) when
// installed so clicks and keys reach elevated windows; otherwise falls back to
// local SendInput without overhead.
class ServicePipe {
   public:
    ~ServicePipe() { Close(); }

    bool Send(const INPUT* inputs, UINT count) {
        std::lock_guard lock(m_mutex);
        bool fresh = false;
        if (m_pipe == INVALID_HANDLE_VALUE) {
            if (!TryConnect()) return false;
            fresh = true;
        }
        if (WriteBatches(inputs, count)) return true;
        Close();
        if (fresh) return false;
        // The helper may have restarted (e.g. session change); try once immediately.
        m_lastAttemptMs = 0;
        if (!TryConnect()) return false;
        if (WriteBatches(inputs, count)) return true;
        Close();
        return false;
    }

    bool IsConnected() {
        std::lock_guard lock(m_mutex);
        return m_pipe != INVALID_HANDLE_VALUE;
    }

    void DisconnectAndReset() {
        std::lock_guard lock(m_mutex);
        Close();
        m_lastAttemptMs = 0;
    }

   private:
    bool TryConnect() {
        const ULONGLONG now = GetTickCount64();
        if (m_lastAttemptMs != 0 && now - m_lastAttemptMs < 2000) return false;
        m_lastAttemptMs = now;
        HANDLE pipe = CreateFileW(rcin::kPipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                  SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
        if (pipe == INVALID_HANDLE_VALUE) return false;
        DWORD mode = PIPE_READMODE_MESSAGE;
        SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr);
        uint32_t ack = 0;
        DWORD got = 0;
        if (!ReadFile(pipe, &ack, sizeof(ack), &got, nullptr) || got != sizeof(ack) || ack != rcin::kMagic) {
            CloseHandle(pipe);
            return false;
        }
        m_pipe = pipe;
        return true;
    }

    bool WriteBatches(const INPUT* inputs, UINT count) {
        constexpr size_t kBufSize = sizeof(rcin::PacketHeader) + rcin::kMaxInputsPerPacket * sizeof(INPUT);
        uint8_t buf[kBufSize];
        UINT offset = 0;
        while (offset < count) {
            const UINT batch = std::min<UINT>(count - offset, rcin::kMaxInputsPerPacket);
            rcin::PacketHeader hdr{rcin::kMagic, rcin::kVersion, batch, sizeof(INPUT)};
            std::memcpy(buf, &hdr, sizeof(hdr));
            std::memcpy(buf + sizeof(hdr), inputs + offset, size_t(batch) * sizeof(INPUT));
            const DWORD bytes = DWORD(sizeof(hdr) + size_t(batch) * sizeof(INPUT));
            DWORD written = 0;
            if (!WriteFile(m_pipe, buf, bytes, &written, nullptr) || written != bytes) return false;
            offset += batch;
        }
        return true;
    }

    void Close() {
        if (m_pipe != INVALID_HANDLE_VALUE) {
            CloseHandle(m_pipe);
            m_pipe = INVALID_HANDLE_VALUE;
        }
    }

    std::mutex m_mutex;
    HANDLE m_pipe = INVALID_HANDLE_VALUE;
    ULONGLONG m_lastAttemptMs = 0;
};

ServicePipe g_servicePipe;

bool IsExtended(unsigned short vk) {
    switch (vk) {
        case VK_RMENU: case VK_RCONTROL: case VK_INSERT: case VK_DELETE: case VK_HOME: case VK_END:
        case VK_PRIOR: case VK_NEXT: case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN:
        case VK_NUMLOCK: case VK_SNAPSHOT: case VK_DIVIDE: case VK_LWIN: case VK_RWIN: case VK_APPS:
            return true;
    }
    return false;
}

void Send(INPUT* inputs, UINT count) {
    if (!inputs || count == 0) return;
    if (!g_servicePipe.Send(inputs, count)) {
        SendInput(count, inputs, sizeof(INPUT));
    }
}

}  // namespace

void MoveMouse(const MonitorInfo& monitor, float u, float v) {
    u = std::fmin(std::fmax(u, 0.f), 1.f);
    v = std::fmin(std::fmax(v, 0.f), 1.f);
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    const float px = monitor.desktopRect.left + u * float(monitor.desktopRect.right - monitor.desktopRect.left - 1);
    const float py = monitor.desktopRect.top + v * float(monitor.desktopRect.bottom - monitor.desktopRect.top - 1);
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dx = LONG(std::lround((px - vx) * 65535.0 / std::max(vw - 1, 1)));
    in.mi.dy = LONG(std::lround((py - vy) * 65535.0 / std::max(vh - 1, 1)));
    in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    Send(&in, 1);
}

void MouseButton(int button, bool down) {
    INPUT in{};
    in.type = INPUT_MOUSE;
    switch (button) {
        case 0: in.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP; break;
        case 1: in.mi.dwFlags = down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP; break;
        case 2: in.mi.dwFlags = down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP; break;
        case 3:
        case 4:
            in.mi.dwFlags = down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
            in.mi.mouseData = button == 3 ? XBUTTON1 : XBUTTON2;
            break;
        default: return;
    }
    {
        std::lock_guard lock(g_mutex);
        if (down)
            g_buttonsDown.insert(button);
        else
            g_buttonsDown.erase(button);
    }
    Send(&in, 1);
}

void MouseWheel(float dx, float dy) {
    std::lock_guard lock(g_mutex);
    g_wheelX += dx * WHEEL_DELTA;
    g_wheelY += dy * WHEEL_DELTA;
    INPUT ins[2]{};
    UINT count = 0;
    // High-resolution wheel: Windows accepts deltas below WHEEL_DELTA.
    if (std::fabs(g_wheelY) >= 10) {
        ins[count].type = INPUT_MOUSE;
        ins[count].mi.dwFlags = MOUSEEVENTF_WHEEL;
        ins[count].mi.mouseData = DWORD(LONG(g_wheelY));
        g_wheelY -= float(LONG(g_wheelY));
        count++;
    }
    if (std::fabs(g_wheelX) >= 10) {
        ins[count].type = INPUT_MOUSE;
        ins[count].mi.dwFlags = MOUSEEVENTF_HWHEEL;
        ins[count].mi.mouseData = DWORD(LONG(g_wheelX));
        g_wheelX -= float(LONG(g_wheelX));
        count++;
    }
    if (count) Send(ins, count);
}

void Key(unsigned short vk, bool down) {
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.wScan = WORD(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC_EX) & 0xFF);
    in.ki.dwFlags = (down ? 0 : KEYEVENTF_KEYUP) | (IsExtended(vk) ? KEYEVENTF_EXTENDEDKEY : 0);
    {
        std::lock_guard lock(g_mutex);
        if (down)
            g_keysDown.insert(vk);
        else
            g_keysDown.erase(vk);
    }
    Send(&in, 1);
}

void Text(const std::wstring& text) {
    std::vector<INPUT> ins;
    ins.reserve(text.size() * 2);
    for (wchar_t c : text) {
        if (c == L'\n' || c == L'\r') {
            Key(VK_RETURN, true);
            Key(VK_RETURN, false);
            continue;
        }
        INPUT down{};
        down.type = INPUT_KEYBOARD;
        down.ki.wScan = c;
        down.ki.dwFlags = KEYEVENTF_UNICODE;
        INPUT up = down;
        up.ki.dwFlags |= KEYEVENTF_KEYUP;
        ins.push_back(down);
        ins.push_back(up);
    }
    if (!ins.empty()) Send(ins.data(), UINT(ins.size()));
}

void ReleaseAll() {
    std::set<int> buttons;
    std::set<unsigned short> keys;
    {
        std::lock_guard lock(g_mutex);
        buttons = g_buttonsDown;
        keys = g_keysDown;
    }
    for (int b : buttons) MouseButton(b, false);
    for (unsigned short k : keys) Key(k, false);
}

}  // namespace rcs::input

namespace rcs::input {

void WakeDisplays() {
    SetThreadExecutionState(ES_DISPLAY_REQUIRED);
    INPUT ins[2]{};
    ins[0].type = ins[1].type = INPUT_MOUSE;
    ins[0].mi.dx = 1;
    ins[0].mi.dwFlags = MOUSEEVENTF_MOVE;
    ins[1].mi.dx = -1;
    ins[1].mi.dwFlags = MOUSEEVENTF_MOVE;
    Send(ins, 2);
}

namespace {

std::wstring ExtractServiceExe(const wchar_t* binPath) {
    if (!binPath || !*binPath) return {};
    while (*binPath == L' ' || *binPath == L'\t') ++binPath;
    if (*binPath == L'"') {
        ++binPath;
        const wchar_t* end = wcschr(binPath, L'"');
        return end ? std::wstring(binPath, end) : std::wstring(binPath);
    }
    const wchar_t* end = binPath;
    while (*end && *end != L' ' && *end != L'\t') ++end;
    return std::wstring(binPath, end);
}

std::wstring CanonicalPathStr(const std::filesystem::path& p) {
    std::error_code ec;
    const auto c = std::filesystem::weakly_canonical(p, ec);
    return (ec ? p.lexically_normal() : c).wstring();
}

}  // namespace

ServiceStatus QueryServiceStatus() {
    ServiceStatus status{};
    status.supported = true;
    const auto expectedExe = ExeDir() / L"rincast-input-service.exe";
    std::error_code ec;
    status.exePresent = std::filesystem::exists(expectedExe, ec);

    if (SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)) {
        SC_HANDLE svc = OpenServiceW(scm, rcin::kServiceName, SERVICE_QUERY_STATUS | SERVICE_QUERY_CONFIG);
        if (!svc && GetLastError() == ERROR_ACCESS_DENIED) {
            svc = OpenServiceW(scm, rcin::kServiceName, SERVICE_QUERY_STATUS);
        }
        if (svc) {
            status.installed = true;
            SERVICE_STATUS_PROCESS sp{};
            DWORD needed = 0;
            if (QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&sp), sizeof(sp), &needed)) {
                status.running = sp.dwCurrentState == SERVICE_RUNNING;
            }
            DWORD cfgSize = 0;
            QueryServiceConfigW(svc, nullptr, 0, &cfgSize);
            if (cfgSize > 0) {
                std::vector<BYTE> cfgBuf(cfgSize);
                auto* cfg = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(cfgBuf.data());
                if (QueryServiceConfigW(svc, cfg, cfgSize, &cfgSize)) {
                    const std::wstring registeredExe = ExtractServiceExe(cfg->lpBinaryPathName);
                    if (!registeredExe.empty()) {
                        status.pathMatches =
                            _wcsicmp(CanonicalPathStr(registeredExe).c_str(), CanonicalPathStr(expectedExe).c_str()) == 0;
                    }
                }
            }
            CloseServiceHandle(svc);
        } else if (GetLastError() == ERROR_ACCESS_DENIED) {
            status.installed = true;
        }
        CloseServiceHandle(scm);
    }

    if (status.pathMatches) {
        if (g_servicePipe.IsConnected()) {
            status.helperReady = true;
        } else if (WaitNamedPipeW(rcin::kPipeName, 0) || GetLastError() == ERROR_SEM_TIMEOUT) {
            status.helperReady = true;
        }
    }
    return status;
}

bool SetServiceInstalled(bool install) {
    const auto exe = ExeDir() / L"rincast-input-service.exe";
    std::error_code ec;
    const bool hasExe = std::filesystem::exists(exe, ec);
    g_servicePipe.DisconnectAndReset();

    if (install) {
        if (!hasExe) return false;
        const int code = RunElevated(exe.wstring(), L"install", true);
        if (code != 0) return false;
        // Give the active-session helper a brief moment to create the pipe.
        for (int i = 0; i < 20; ++i) {
            const auto st = QueryServiceStatus();
            if (st.running && st.pathMatches && st.helperReady) return true;
            Sleep(150);
        }
        const auto st = QueryServiceStatus();
        return st.running && st.pathMatches;
    }

    int code = -1;
    if (hasExe) {
        code = RunElevated(exe.wstring(), L"remove", true);
    } else {
        wchar_t system[MAX_PATH];
        GetSystemDirectoryW(system, MAX_PATH);
        const std::wstring cmd = std::wstring(system) + L"\\cmd.exe";
        code = RunElevated(cmd, L"/c sc stop RinCastInputService & sc delete RinCastInputService", true);
    }
    if (code != 0) return false;
    return !QueryServiceStatus().installed;
}

}  // namespace rcs::input
