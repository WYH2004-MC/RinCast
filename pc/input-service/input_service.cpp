// rincast-input-service: Windows SYSTEM service and per-session input helper.
//
// RinCast Streamer runs as a standard desktop user (asInvoker), so Windows UIPI
// drops its SendInput calls whenever the cursor targets an elevated (admin)
// window. This small companion solves that without elevating the streamer:
//
//   rincast-input-service --service    Windows Service (Session 0, LocalSystem)
//   rincast-input-service --helper     Launched by --service in the active
//                                      console session; receives INPUT batches
//                                      from RinCast Streamer.exe in the same
//                                      install directory and injects them on
//                                      the active input desktop.
//   rincast-input-service install      Register (or update) and start the service
//   rincast-input-service stop         Stop the service if running
//   rincast-input-service remove       Stop and delete the service
//   rincast-input-service status       Print the service state
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <sddl.h>
#include <wtsapi32.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "input_ipc.h"

namespace fs = std::filesystem;

namespace {

std::wstring SelfPath() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, buf.data(), DWORD(buf.size()));
        if (n == 0) return {};
        if (n < buf.size() - 1) {
            buf.resize(n);
            return buf;
        }
        buf.resize(buf.size() * 2);
    }
}

std::wstring CanonicalPath(const fs::path& p) {
    std::error_code ec;
    const fs::path c = fs::weakly_canonical(p, ec);
    return (ec ? p.lexically_normal() : c).wstring();
}

// Security descriptor helper backed by LocalFree.
struct SecurityDescriptor {
    PSECURITY_DESCRIPTOR sd = nullptr;
    SECURITY_ATTRIBUTES sa{};

    bool FromSddl(const wchar_t* sddl) {
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &sd, nullptr)) return false;
        sa.nLength = sizeof(sa);
        sa.lpSecurityDescriptor = sd;
        sa.bInheritHandle = FALSE;
        return true;
    }

    ~SecurityDescriptor() {
        if (sd) LocalFree(sd);
    }
};

// Keeps the helper thread attached to whichever desktop currently receives input
// (normally "Default", or "Winlogon" on lock screen / UAC secure desktop).
class DesktopSync {
   public:
    ~DesktopSync() {
        if (m_desk) CloseDesktop(m_desk);
    }

    bool EnsureInputDesktop() {
        HDESK inputDesk = OpenInputDesktop(0, FALSE, MAXIMUM_ALLOWED);
        if (!inputDesk) return false;
        HDESK currentDesk = GetThreadDesktop(GetCurrentThreadId());
        wchar_t inputName[256] = {};
        wchar_t currentName[256] = {};
        DWORD len = 0;
        const bool same = currentDesk &&
                          GetUserObjectInformationW(inputDesk, UOI_NAME, inputName, sizeof(inputName), &len) &&
                          GetUserObjectInformationW(currentDesk, UOI_NAME, currentName, sizeof(currentName), &len) &&
                          _wcsicmp(inputName, currentName) == 0;
        if (same) {
            CloseDesktop(inputDesk);
            return true;
        }
        if (!SetThreadDesktop(inputDesk)) {
            CloseDesktop(inputDesk);
            return false;
        }
        if (m_desk) CloseDesktop(m_desk);
        m_desk = inputDesk;
        return true;
    }

   private:
    HDESK m_desk = nullptr;
};

// Accepts only RinCast Streamer.exe from the same install folder and interactive session.
bool VerifyClient(HANDLE pipe, DWORD expectedSession, const std::wstring& expectedExe) {
    ULONG clientPid = 0;
    if (!GetNamedPipeClientProcessId(pipe, &clientPid) || clientPid == 0) return false;
    DWORD clientSession = 0;
    if (!ProcessIdToSessionId(clientPid, &clientSession) || clientSession != expectedSession) return false;

    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, clientPid);
    if (!proc) return false;
    std::wstring path(MAX_PATH * 2, L'\0');
    DWORD len = DWORD(path.size());
    const BOOL ok = QueryFullProcessImageNameW(proc, 0, path.data(), &len);
    CloseHandle(proc);
    if (!ok || len == 0) return false;
    path.resize(len);

    return _wcsicmp(CanonicalPath(path).c_str(), expectedExe.c_str()) == 0;
}

bool ShouldStop(const std::vector<HANDLE>& stopHandles) {
    if (stopHandles.empty()) return false;
    const DWORD r = WaitForMultipleObjects(DWORD(stopHandles.size()), stopHandles.data(), FALSE, 0);
    return r >= WAIT_OBJECT_0 && r < WAIT_OBJECT_0 + stopHandles.size();
}

// Waits for an overlapped I/O event or any stop handle. Returns true if the I/O completed.
bool WaitIoOrStop(HANDLE pipe, OVERLAPPED& ov, const std::vector<HANDLE>& stopHandles, DWORD& bytes) {
    std::vector<HANDLE> waits;
    waits.reserve(1 + stopHandles.size());
    waits.push_back(ov.hEvent);
    for (HANDLE h : stopHandles) waits.push_back(h);

    const DWORD r = WaitForMultipleObjects(DWORD(waits.size()), waits.data(), FALSE, INFINITE);
    if (r == WAIT_OBJECT_0) {
        return GetOverlappedResult(pipe, &ov, &bytes, FALSE) != FALSE;
    }
    CancelIoEx(pipe, &ov);
    DWORD dummy = 0;
    GetOverlappedResult(pipe, &ov, &dummy, TRUE);
    return false;
}

int RunHelper(DWORD parentPid, const std::wstring& stopEventName) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    std::vector<HANDLE> stopHandles;
    HANDLE stopEvent = nullptr;
    if (!stopEventName.empty()) {
        stopEvent = OpenEventW(SYNCHRONIZE, FALSE, stopEventName.c_str());
        if (stopEvent) stopHandles.push_back(stopEvent);
    }
    HANDLE parentProc = nullptr;
    if (parentPid != 0) {
        parentProc = OpenProcess(SYNCHRONIZE, FALSE, parentPid);
        if (!parentProc) {
            if (stopEvent) CloseHandle(stopEvent);
            return 0;  // parent already gone
        }
        stopHandles.push_back(parentProc);
    }

    auto cleanup = [&] {
        if (stopEvent) CloseHandle(stopEvent);
        if (parentProc) CloseHandle(parentProc);
    };

    DWORD mySession = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &mySession);
    const std::wstring expectedExe = CanonicalPath(fs::path(SelfPath()).parent_path() / L"RinCast Streamer.exe");

    // Allow SYSTEM full access and interactive desktop users (Medium+ IL) read/write.
    // Low-IL / AppContainer sandboxes cannot write; non-RinCast processes are rejected by VerifyClient.
    SecurityDescriptor pipeSd;
    if (!pipeSd.FromSddl(L"D:(A;;GA;;;SY)(A;;GRGW;;;IU)S:(ML;;NW;;;ME)")) {
        cleanup();
        return 1;
    }

    // Retry briefly if the previous helper is still releasing the pipe after a session switch.
    HANDLE pipe = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 30 && !ShouldStop(stopHandles); attempt++) {
        pipe = CreateNamedPipeW(
            rcin::kPipeName,
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            1, 64, 65536, 0, &pipeSd.sa);
        if (pipe != INVALID_HANDLE_VALUE) break;
        if (!stopHandles.empty()) {
            WaitForMultipleObjects(DWORD(stopHandles.size()), stopHandles.data(), FALSE, 100);
        } else {
            Sleep(100);
        }
    }
    if (pipe == INVALID_HANDLE_VALUE) {
        cleanup();
        return 1;
    }

    HANDLE ioEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ioEvent) {
        CloseHandle(pipe);
        cleanup();
        return 1;
    }

    DesktopSync desktop;
    desktop.EnsureInputDesktop();

    constexpr size_t kMaxPacketBytes = sizeof(rcin::PacketHeader) + rcin::kMaxInputsPerPacket * sizeof(INPUT);
    std::vector<uint8_t> buf(kMaxPacketBytes);
    INPUT inputs[rcin::kMaxInputsPerPacket]{};

    while (!ShouldStop(stopHandles)) {
        ResetEvent(ioEvent);
        OVERLAPPED ov{};
        ov.hEvent = ioEvent;
        BOOL connected = ConnectNamedPipe(pipe, &ov);
        if (!connected) {
            const DWORD err = GetLastError();
            if (err == ERROR_PIPE_CONNECTED) {
                connected = TRUE;
            } else if (err == ERROR_IO_PENDING) {
                DWORD dummy = 0;
                connected = WaitIoOrStop(pipe, ov, stopHandles, dummy) ? TRUE : FALSE;
            } else {
                if (!stopHandles.empty()) {
                    WaitForMultipleObjects(DWORD(stopHandles.size()), stopHandles.data(), FALSE, 100);
                } else {
                    Sleep(100);
                }
                continue;
            }
        }
        if (!connected || ShouldStop(stopHandles)) break;

        if (!VerifyClient(pipe, mySession, expectedExe)) {
            DisconnectNamedPipe(pipe);
            continue;
        }

        // Send a one-time connect ACK so a rejected/portable streamer falls back cleanly.
        {
            ResetEvent(ioEvent);
            OVERLAPPED wov{};
            wov.hEvent = ioEvent;
            const uint32_t ack = rcin::kMagic;
            DWORD written = 0;
            BOOL wok = WriteFile(pipe, &ack, sizeof(ack), &written, &wov);
            if (!wok && GetLastError() == ERROR_IO_PENDING) {
                wok = WaitIoOrStop(pipe, wov, stopHandles, written) ? TRUE : FALSE;
            }
            if (!wok || written != sizeof(ack)) {
                DisconnectNamedPipe(pipe);
                continue;
            }
        }

        while (!ShouldStop(stopHandles)) {
            ResetEvent(ioEvent);
            OVERLAPPED rov{};
            rov.hEvent = ioEvent;
            DWORD bytesRead = 0;
            BOOL ok = ReadFile(pipe, buf.data(), DWORD(buf.size()), &bytesRead, &rov);
            if (!ok) {
                const DWORD err = GetLastError();
                if (err == ERROR_IO_PENDING) {
                    ok = WaitIoOrStop(pipe, rov, stopHandles, bytesRead) ? TRUE : FALSE;
                }
            }
            if (!ok || bytesRead == 0) break;

            if (bytesRead < sizeof(rcin::PacketHeader)) continue;
            rcin::PacketHeader hdr{};
            std::memcpy(&hdr, buf.data(), sizeof(hdr));
            if (hdr.magic != rcin::kMagic || hdr.version != rcin::kVersion || hdr.inputSize != sizeof(INPUT) ||
                hdr.count == 0 || hdr.count > rcin::kMaxInputsPerPacket)
                continue;
            const size_t expectedBytes = sizeof(rcin::PacketHeader) + size_t(hdr.count) * sizeof(INPUT);
            if (bytesRead != expectedBytes) continue;

            std::memcpy(inputs, buf.data() + sizeof(rcin::PacketHeader), size_t(hdr.count) * sizeof(INPUT));
            desktop.EnsureInputDesktop();
            if (SendInput(hdr.count, inputs, sizeof(INPUT)) == 0 && hdr.count > 0) {
                // Desktop may have switched mid-packet; re-attach and retry once.
                if (desktop.EnsureInputDesktop()) SendInput(hdr.count, inputs, sizeof(INPUT));
            }
        }

        DisconnectNamedPipe(pipe);
    }

    CloseHandle(ioEvent);
    CloseHandle(pipe);
    cleanup();
    return 0;
}

// ---- Windows Service (Session 0, LocalSystem) -------------------------------------------

SERVICE_STATUS_HANDLE g_statusHandle = nullptr;
SERVICE_STATUS g_status{};
HANDLE g_serviceStopEvent = nullptr;
HANDLE g_sessionChangeEvent = nullptr;

void ReportStatus(DWORD state, DWORD exitCode = NO_ERROR, DWORD waitHint = 0) {
    static DWORD checkpoint = 1;
    g_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_status.dwCurrentState = state;
    g_status.dwWin32ExitCode = exitCode;
    g_status.dwWaitHint = waitHint;
    g_status.dwControlsAccepted =
        state == SERVICE_RUNNING ? (SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_SESSIONCHANGE) : 0;
    g_status.dwCheckPoint = (state == SERVICE_RUNNING || state == SERVICE_STOPPED) ? 0 : checkpoint++;
    if (g_statusHandle) SetServiceStatus(g_statusHandle, &g_status);
}

DWORD WINAPI ServiceCtrlHandler(DWORD control, DWORD eventType, void* /*eventData*/, void* /*context*/) {
    switch (control) {
        case SERVICE_CONTROL_STOP:
        case SERVICE_CONTROL_SHUTDOWN:
            ReportStatus(SERVICE_STOP_PENDING, NO_ERROR, 5000);
            if (g_serviceStopEvent) SetEvent(g_serviceStopEvent);
            return NO_ERROR;
        case SERVICE_CONTROL_SESSIONCHANGE:
            if (eventType == WTS_CONSOLE_CONNECT || eventType == WTS_CONSOLE_DISCONNECT ||
                eventType == WTS_SESSION_LOGON || eventType == WTS_SESSION_UNLOCK) {
                if (g_sessionChangeEvent) SetEvent(g_sessionChangeEvent);
            }
            return NO_ERROR;
        case SERVICE_CONTROL_INTERROGATE:
            if (g_statusHandle) SetServiceStatus(g_statusHandle, &g_status);
            return NO_ERROR;
        default:
            return ERROR_CALL_NOT_IMPLEMENTED;
    }
}

bool SpawnHelperInSession(DWORD sessionId, const std::wstring& stopEventName, PROCESS_INFORMATION& piOut) {
    HANDLE selfToken = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY, &selfToken)) return false;

    HANDLE sessionToken = nullptr;
    const BOOL dupOk = DuplicateTokenEx(selfToken, MAXIMUM_ALLOWED, nullptr, SecurityIdentification, TokenPrimary,
                                        &sessionToken);
    CloseHandle(selfToken);
    if (!dupOk) return false;

    if (!SetTokenInformation(sessionToken, TokenSessionId, &sessionId, sizeof(sessionId))) {
        CloseHandle(sessionToken);
        return false;
    }
    DWORD uiAccess = 1;
    SetTokenInformation(sessionToken, TokenUIAccess, &uiAccess, sizeof(uiAccess));  // best-effort

    const std::wstring exe = SelfPath();
    std::wstring cmd = L"\"" + exe + L"\" --helper --parent-pid " + std::to_wstring(GetCurrentProcessId()) +
                       L" --stop-event \"" + stopEventName + L"\"";
    wchar_t desktop[] = L"winsta0\\default";
    STARTUPINFOW si{sizeof(si)};
    si.lpDesktop = desktop;

    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessAsUserW(sessionToken, exe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                                         CREATE_NO_WINDOW | DETACHED_PROCESS, nullptr, nullptr, &si, &pi);
    CloseHandle(sessionToken);
    if (!ok) return false;
    piOut = pi;
    return true;
}

void StopHelperProcess(HANDLE helperStopEvent, PROCESS_INFORMATION& pi) {
    if (helperStopEvent) SetEvent(helperStopEvent);
    if (pi.hProcess) {
        if (WaitForSingleObject(pi.hProcess, 3000) != WAIT_OBJECT_0) {
            TerminateProcess(pi.hProcess, 0);
            WaitForSingleObject(pi.hProcess, 2000);
        }
        CloseHandle(pi.hProcess);
        pi.hProcess = nullptr;
    }
    if (pi.hThread) {
        CloseHandle(pi.hThread);
        pi.hThread = nullptr;
    }
}

void WINAPI ServiceMain(DWORD /*argc*/, LPWSTR* /*argv*/) {
    g_statusHandle = RegisterServiceCtrlHandlerExW(rcin::kServiceName, ServiceCtrlHandler, nullptr);
    if (!g_statusHandle) return;

    ReportStatus(SERVICE_START_PENDING, NO_ERROR, 5000);
    g_serviceStopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_sessionChangeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_serviceStopEvent || !g_sessionChangeEvent) {
        if (g_serviceStopEvent) CloseHandle(g_serviceStopEvent);
        if (g_sessionChangeEvent) CloseHandle(g_sessionChangeEvent);
        ReportStatus(SERVICE_STOPPED, GetLastError());
        return;
    }

    ReportStatus(SERVICE_RUNNING);

    SecurityDescriptor eventSd;
    eventSd.FromSddl(L"D:(A;;GA;;;SY)");

    uint64_t seq = 0;
    while (WaitForSingleObject(g_serviceStopEvent, 0) != WAIT_OBJECT_0) {
        const DWORD activeSession = WTSGetActiveConsoleSessionId();
        if (activeSession == 0xFFFFFFFF) {
            HANDLE waits[2] = {g_serviceStopEvent, g_sessionChangeEvent};
            WaitForMultipleObjects(2, waits, FALSE, 1000);
            continue;
        }

        const std::wstring helperStopName =
            L"Global\\RinCastInputHelperStop." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(++seq);
        HANDLE helperStopEvent = CreateEventW(eventSd.sd ? &eventSd.sa : nullptr, TRUE, FALSE, helperStopName.c_str());

        PROCESS_INFORMATION pi{};
        if (!SpawnHelperInSession(activeSession, helperStopName, pi)) {
            if (helperStopEvent) CloseHandle(helperStopEvent);
            HANDLE waits[2] = {g_serviceStopEvent, g_sessionChangeEvent};
            WaitForMultipleObjects(2, waits, FALSE, 1000);
            continue;
        }

        // Supervise the helper until stop, helper exit, or active console session change.
        for (;;) {
            HANDLE waits[3] = {g_serviceStopEvent, g_sessionChangeEvent, pi.hProcess};
            const DWORD r = WaitForMultipleObjects(3, waits, FALSE, 2000);
            if (r == WAIT_OBJECT_0) {
                StopHelperProcess(helperStopEvent, pi);
                break;
            }
            if (r == WAIT_OBJECT_0 + 2) {
                // Helper exited unexpectedly; throttle respawn.
                CloseHandle(pi.hProcess);
                CloseHandle(pi.hThread);
                pi = {};
                WaitForSingleObject(g_serviceStopEvent, 1000);
                break;
            }
            // Session change event or periodic check: respawn only if active console session changed.
            if (WTSGetActiveConsoleSessionId() != activeSession) {
                StopHelperProcess(helperStopEvent, pi);
                break;
            }
        }

        if (helperStopEvent) CloseHandle(helperStopEvent);
    }

    CloseHandle(g_serviceStopEvent);
    CloseHandle(g_sessionChangeEvent);
    g_serviceStopEvent = nullptr;
    g_sessionChangeEvent = nullptr;
    ReportStatus(SERVICE_STOPPED);
}

int RunService() {
    wchar_t name[64];
    wcscpy_s(name, rcin::kServiceName);
    SERVICE_TABLE_ENTRYW table[] = {{name, ServiceMain}, {nullptr, nullptr}};
    return StartServiceCtrlDispatcherW(table) ? 0 : 1;
}

// ---- CLI: install / stop / remove / status ----------------------------------------------

bool WaitServiceState(SC_HANDLE svc, DWORD desiredState, DWORD timeoutMs) {
    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
    for (;;) {
        SERVICE_STATUS_PROCESS st{};
        DWORD needed = 0;
        if (!QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&st), sizeof(st), &needed))
            return false;
        if (st.dwCurrentState == desiredState) return true;
        if (GetTickCount64() >= deadline) return false;
        Sleep(100);
    }
}

bool StopServiceHandle(SC_HANDLE svc) {
    SERVICE_STATUS_PROCESS st{};
    DWORD needed = 0;
    if (!QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&st), sizeof(st), &needed))
        return false;
    if (st.dwCurrentState == SERVICE_STOPPED) return true;
    SERVICE_STATUS ignored{};
    if (st.dwCurrentState != SERVICE_STOP_PENDING) ControlService(svc, SERVICE_CONTROL_STOP, &ignored);
    return WaitServiceState(svc, SERVICE_STOPPED, 10000);
}

int CmdStop() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) {
        std::fprintf(stderr, "OpenSCManager failed (%lu)\n", GetLastError());
        return 1;
    }
    SC_HANDLE svc = OpenServiceW(scm, rcin::kServiceName, SERVICE_STOP | SERVICE_QUERY_STATUS);
    if (!svc) {
        const DWORD err = GetLastError();
        CloseServiceHandle(scm);
        if (err == ERROR_SERVICE_DOES_NOT_EXIST) return 0;
        std::fprintf(stderr, "OpenService failed (%lu)\n", err);
        return 1;
    }
    const bool stopped = StopServiceHandle(svc);
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return stopped ? 0 : 1;
}

int CmdRemove() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) {
        std::fprintf(stderr, "OpenSCManager failed (%lu)\n", GetLastError());
        return 1;
    }
    SC_HANDLE svc = OpenServiceW(scm, rcin::kServiceName, SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE);
    if (!svc) {
        const DWORD err = GetLastError();
        CloseServiceHandle(scm);
        if (err == ERROR_SERVICE_DOES_NOT_EXIST) return 0;
        std::fprintf(stderr, "OpenService failed (%lu)\n", err);
        return 1;
    }
    StopServiceHandle(svc);
    const BOOL deleted = DeleteService(svc);
    const DWORD err = GetLastError();
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    if (!deleted && err != ERROR_SERVICE_MARKED_FOR_DELETE) {
        std::fprintf(stderr, "DeleteService failed (%lu)\n", err);
        return 1;
    }
    return 0;
}

int CmdInstall() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT | SC_MANAGER_CREATE_SERVICE);
    if (!scm) {
        std::fprintf(stderr, "OpenSCManager failed (%lu). Run as Administrator.\n", GetLastError());
        return 1;
    }
    const std::wstring binPath = L"\"" + SelfPath() + L"\" --service";
    SC_HANDLE svc = OpenServiceW(scm, rcin::kServiceName, SERVICE_ALL_ACCESS);
    if (svc) {
        StopServiceHandle(svc);
        if (!ChangeServiceConfigW(svc, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
                                  binPath.c_str(), nullptr, nullptr, nullptr, L"LocalSystem", L"",
                                  rcin::kServiceDisplayName)) {
            std::fprintf(stderr, "ChangeServiceConfig failed (%lu)\n", GetLastError());
            CloseServiceHandle(svc);
            CloseServiceHandle(scm);
            return 1;
        }
    } else {
        svc = CreateServiceW(scm, rcin::kServiceName, rcin::kServiceDisplayName, SERVICE_ALL_ACCESS,
                             SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, binPath.c_str(),
                             nullptr, nullptr, nullptr, nullptr, nullptr);
        if (!svc) {
            std::fprintf(stderr, "CreateService failed (%lu)\n", GetLastError());
            CloseServiceHandle(scm);
            return 1;
        }
    }

    SERVICE_DESCRIPTIONW desc{};
    desc.lpDescription = const_cast<wchar_t*>(rcin::kServiceDescription);
    ChangeServiceConfig2W(svc, SERVICE_CONFIG_DESCRIPTION, &desc);

    SC_ACTION actions[3] = {
        {SC_ACTION_RESTART, 2000},
        {SC_ACTION_RESTART, 5000},
        {SC_ACTION_RESTART, 10000},
    };
    SERVICE_FAILURE_ACTIONSW fa{};
    fa.dwResetPeriod = 86400;
    fa.cActions = 3;
    fa.lpsaActions = actions;
    ChangeServiceConfig2W(svc, SERVICE_CONFIG_FAILURE_ACTIONS, &fa);

    if (!StartServiceW(svc, 0, nullptr)) {
        const DWORD err = GetLastError();
        if (err != ERROR_SERVICE_ALREADY_RUNNING) {
            std::fprintf(stderr, "StartService failed (%lu)\n", err);
            CloseServiceHandle(svc);
            CloseServiceHandle(scm);
            return 1;
        }
    }
    const bool running = WaitServiceState(svc, SERVICE_RUNNING, 10000);
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    if (!running) {
        std::fprintf(stderr, "RinCastInputService did not reach RUNNING state.\n");
        return 1;
    }
    return 0;
}

int CmdStatus() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) {
        std::fprintf(stderr, "OpenSCManager failed (%lu)\n", GetLastError());
        return 1;
    }
    SC_HANDLE svc = OpenServiceW(scm, rcin::kServiceName, SERVICE_QUERY_STATUS);
    if (!svc) {
        const DWORD err = GetLastError();
        CloseServiceHandle(scm);
        if (err == ERROR_SERVICE_DOES_NOT_EXIST) {
            std::printf("not installed\n");
            return 0;
        }
        std::fprintf(stderr, "OpenService failed (%lu)\n", err);
        return 1;
    }
    SERVICE_STATUS_PROCESS st{};
    DWORD needed = 0;
    const BOOL ok =
        QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&st), sizeof(st), &needed);
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    if (!ok) return 1;
    switch (st.dwCurrentState) {
        case SERVICE_RUNNING: std::printf("running (pid %lu)\n", st.dwProcessId); break;
        case SERVICE_STOPPED: std::printf("stopped\n"); break;
        case SERVICE_START_PENDING: std::printf("starting\n"); break;
        case SERVICE_STOP_PENDING: std::printf("stopping\n"); break;
        default: std::printf("state %lu\n", st.dwCurrentState); break;
    }
    return 0;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) {
        std::printf("usage: rincast-input-service install | stop | remove | status | --service | --helper\n");
        return 1;
    }
    const std::wstring cmd = argv[1];
    if (cmd == L"--service") return RunService();
    if (cmd == L"--helper") {
        DWORD parentPid = 0;
        std::wstring stopEvent;
        for (int i = 2; i + 1 < argc; i++) {
            if (wcscmp(argv[i], L"--parent-pid") == 0) parentPid = wcstoul(argv[++i], nullptr, 10);
            else if (wcscmp(argv[i], L"--stop-event") == 0) stopEvent = argv[++i];
        }
        return RunHelper(parentPid, stopEvent);
    }
    if (cmd == L"install") return CmdInstall();
    if (cmd == L"stop") return CmdStop();
    if (cmd == L"remove") return CmdRemove();
    if (cmd == L"status") return CmdStatus();
    std::printf("usage: rincast-input-service install | stop | remove | status | --service | --helper\n");
    return 1;
}
