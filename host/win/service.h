// farpoint-host as a Windows service ("FarpointHost", LocalSystem, automatic start).
//
// The service itself streams nothing: it keeps one farpoint-host running as SYSTEM inside the active
// console session, the same executable with the service's arguments. Only a process there can reach
// the sign-in screen and UAC prompts (the secure desktop): the host follows whichever desktop has the
// input. The host is started at boot (before anyone signs in), restarted if it exits, and moved when the
// console session changes (another user, a remote session taking the console). To stop it, the service
// sets an event the host watches (--stop-event), so the client gets a goodbye; after a few seconds the
// host is ended (its job object).
//
//   farpoint-host --install-service [HOST ARGS]   register (or update) and start; opens the firewall
//   farpoint-host --uninstall-service             stop and remove; closes the firewall
//   farpoint-host --service [HOST ARGS]           (what the service control manager runs)
// The host logs its events to <state>\host.log and every line, the per-second stats too, to compressed
// daily files in <state>\logs (common/farpoint_log.h); the service logs to <state>\service.log.
#pragma once

#include "../../common/farpoint_platform.h"

#include <sddl.h>
#include <wtsapi32.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <string>
#include <vector>

namespace svc {

constexpr const wchar_t* kName = L"FarpointHost";
constexpr const wchar_t* kStopEvent = L"Global\\FarpointHostStop";

inline std::wstring g_state_dir, g_args;   // the host's state directory; the arguments the host gets
inline SERVICE_STATUS_HANDLE g_status_h = nullptr;
inline SERVICE_STATUS g_status{};
inline HANDLE g_quit = nullptr, g_session = nullptr;
inline bool g_shutdown = false;   // the PC shutting down (not just the service stopping)

inline std::wstring widen(const std::string& s) {
    std::wstring w(s.size() + 1, L'\0');
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), int(w.size()));
    w.resize(n > 0 ? size_t(n - 1) : 0);
    return w;
}

inline std::wstring exe_path() {
    wchar_t p[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, p, MAX_PATH);
    return std::wstring(p, n);
}

inline void log(const char* fmt, ...) __attribute__((format(gnu_printf, 1, 2)));
inline void log(const char* fmt, ...) {
    FILE* f = _wfopen((g_state_dir + L"\\service.log").c_str(), L"a");
    if (!f) return;
    std::time_t t = std::time(nullptr);
    char ts[32];
    std::strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", std::localtime(&t));
    std::fprintf(f, "%s ", ts);
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(f, fmt, ap);
    va_end(ap);
    std::fputc('\n', f);
    std::fclose(f);
}

inline void set_state(DWORD state, DWORD wait_hint = 0) {
    g_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_status.dwCurrentState = state;
    g_status.dwControlsAccepted =
        state == SERVICE_RUNNING ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_SESSIONCHANGE : 0;
    g_status.dwWaitHint = wait_hint;
    g_status.dwWin32ExitCode = NO_ERROR;
    if (state == SERVICE_START_PENDING || state == SERVICE_STOP_PENDING) g_status.dwCheckPoint++;
    else g_status.dwCheckPoint = 0;
    SetServiceStatus(g_status_h, &g_status);
}

inline DWORD WINAPI control(DWORD code, DWORD, LPVOID, LPVOID) {
    switch (code) {
    case SERVICE_CONTROL_SHUTDOWN:
        g_shutdown = true;
        [[fallthrough]];
    case SERVICE_CONTROL_STOP:
        set_state(SERVICE_STOP_PENDING, 8000);
        SetEvent(g_quit);
        return NO_ERROR;
    case SERVICE_CONTROL_SESSIONCHANGE:
        SetEvent(g_session);
        return NO_ERROR;
    case SERVICE_CONTROL_INTERROGATE:
        return NO_ERROR;
    }
    return ERROR_CALL_NOT_IMPLEMENTED;
}

// Extra host arguments from <state>\host.conf (C:\ProgramData\Farpoint\host.conf): lines not starting with
// '#', joined. Read at every host start, so an edit applies at the next one (restart the service), and an
// update (the installer registers the service again, without arguments) keeps them. E.g. --console hdmi.
inline std::wstring conf_args() {
    std::wstring out;
    FILE* f = _wfopen((g_state_dir + L"\\host.conf").c_str(), L"r");
    if (!f) return out;
    char line[1024];
    while (std::fgets(line, sizeof line, f)) {
        std::string l = line;
        while (!l.empty() && (l.back() == '\n' || l.back() == '\r' || l.back() == ' ')) l.pop_back();
        size_t b = l.find_first_not_of(" \t");
        if (b == std::string::npos || l[b] == '#') continue;
        out += L" " + widen(l.substr(b));
    }
    std::fclose(f);
    return out;
}
inline std::wstring host_args() { return g_args + conf_args(); }

// farpoint-host as SYSTEM in `session`, in the job (ended with the service). nullptr on failure.
// args: the host's own (empty: the service's host arguments and logs).
inline HANDLE launch(DWORD session, HANDLE job, const std::wstring& args = L"") {
    HANDLE tok = nullptr, prim = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ASSIGN_PRIMARY | TOKEN_ADJUST_SESSIONID |
                                                   TOKEN_ADJUST_DEFAULT, &tok) ||
        !DuplicateTokenEx(tok, MAXIMUM_ALLOWED, nullptr, SecurityImpersonation, TokenPrimary, &prim) ||
        !SetTokenInformation(prim, TokenSessionId, &session, sizeof session)) {
        log("launch: token for session %lu: error %lu", session, GetLastError());
        if (tok) CloseHandle(tok);
        if (prim) CloseHandle(prim);
        return nullptr;
    }
    CloseHandle(tok);
    std::wstring exe = exe_path();
    std::wstring cmd = args.empty() ? L"\"" + exe + L"\" --log \"" + g_state_dir + L"\\host.log\" --log-dir \"" + g_state_dir + L"\\logs\" --stop-event " + kStopEvent + L" " + host_args()
                                    : L"\"" + exe + L"\" " + args;
    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.lpDesktop = const_cast<wchar_t*>(L"winsta0\\default");
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessAsUserW(prim, exe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                                   CREATE_NO_WINDOW | CREATE_SUSPENDED | CREATE_NEW_PROCESS_GROUP, nullptr, nullptr, &si, &pi);
    DWORD err = GetLastError();
    CloseHandle(prim);
    if (!ok) { log("launch: CreateProcessAsUser in session %lu: error %lu", session, err); return nullptr; }
    AssignProcessToJobObject(job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    if (args.empty()) log("host started in session %lu (pid %lu)%s%ls", session, pi.dwProcessId,
                          conf_args().empty() ? "" : "; host.conf:", conf_args().c_str());
    return pi.hProcess;
}

// The recovery console (the host's --console) back on the desktop, through farpoint-host --release-console
// in the console session: the host is stopping or keeps failing, so it can't keep the desktop on the virtual
// monitors any more. Nothing without --console.
inline void release_console(DWORD session, HANDLE job, const char* why) {
    if ((host_args() + L" ").find(L"--console ") == std::wstring::npos || session == 0xFFFFFFFF) return;
    HANDLE p = launch(session, job, L"--release-console");
    DWORD code = 1;
    if (p) {
        WaitForSingleObject(p, 10000);
        GetExitCodeProcess(p, &code);
        CloseHandle(p);
    }
    log("console released (%s): %s", why, code == 0 ? "ok" : "failed");
}

// Asks the host to finish (its client gets BYE), then ends it if it doesn't within a few seconds.
inline void stop_host(HANDLE& proc, HANDLE stop_event) {
    if (!proc) return;
    SetEvent(stop_event);
    if (WaitForSingleObject(proc, 5000) != WAIT_OBJECT_0) {
        log("host did not stop in time: ended");
        TerminateProcess(proc, 1);
        WaitForSingleObject(proc, 2000);
    }
    CloseHandle(proc);
    proc = nullptr;
    ResetEvent(stop_event);
}

inline void WINAPI service_main(DWORD, LPWSTR*) {
    g_status_h = RegisterServiceCtrlHandlerExW(kName, control, nullptr);
    if (!g_status_h) return;
    set_state(SERVICE_START_PENDING, 3000);
    g_quit = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_session = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    // The stop event: SYSTEM and Administrators only.
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof sa;
    ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;SY)(A;;GA;;;BA)", SDDL_REVISION_1, &sa.lpSecurityDescriptor, nullptr);
    HANDLE stop_event = CreateEventW(&sa, TRUE, FALSE, kStopEvent);
    LocalFree(sa.lpSecurityDescriptor);
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li);
    set_state(SERVICE_RUNNING);
    log("service running");

    HANDLE host = nullptr;
    DWORD host_session = 0xFFFFFFFF;
    ULONGLONG started = 0, backoff_ms = 0;
    for (;;) {
        DWORD console = WTSGetActiveConsoleSessionId();
        if (host && WaitForSingleObject(host, 0) == WAIT_OBJECT_0) {
            DWORD code = 0;
            GetExitCodeProcess(host, &code);
            CloseHandle(host);
            host = nullptr;
            // Quick exits in a row back off (up to 30 s) instead of spinning.
            backoff_ms = GetTickCount64() - started < 10000 ? std::min<ULONGLONG>(backoff_ms ? backoff_ms * 2 : 1000, 30000) : 0;
            log("host exited (code 0x%lx); restarting in %llu ms", code, backoff_ms);
            if (backoff_ms >= 2000) release_console(host_session, job, "host keeps failing");   // 2 quick exits in a row
            if (WaitForSingleObject(g_quit, DWORD(backoff_ms)) == WAIT_OBJECT_0) break;
        }
        if (host && console != host_session) {
            log("console session %lu -> %lu: moving the host", host_session, console);
            stop_host(host, stop_event);
        }
        if (!host && console != 0xFFFFFFFF) {
            host = launch(console, job);
            host_session = console;
            started = GetTickCount64();
        }
        HANDLE wait[3] = {g_quit, g_session, host};
        DWORD r = WaitForMultipleObjects(host ? 3 : 2, wait, FALSE, host ? 5000 : 1000);
        if (r == WAIT_OBJECT_0) break;
    }
    stop_host(host, stop_event);
    if (!g_shutdown) release_console(host_session, job, "service stopped");
    CloseHandle(job);
    log("service stopped");
    set_state(SERVICE_STOPPED);
}

inline int run(const std::wstring& state_dir, const std::wstring& args) {
    g_state_dir = state_dir;
    g_args = args;
    SERVICE_TABLE_ENTRYW table[] = {{const_cast<wchar_t*>(kName), service_main}, {nullptr, nullptr}};
    if (!StartServiceCtrlDispatcherW(table)) {
        std::fprintf(stderr, "farpoint-host: --service is for the service control manager (error %lu)\n", GetLastError());
        return 1;
    }
    return 0;
}

// Inbound rules (private and domain networks): the control port and discovery (TCP+UDP `port`), and the
// host program itself for the session's UDP port (the microphone comes in on a port chosen per session).
inline bool firewall(bool open, int port) {
    std::string p = std::to_string(port);
    std::system("netsh advfirewall firewall delete rule name=\"Farpoint host\" >nul 2>&1");
    if (!open) return true;
    std::string base = "netsh advfirewall firewall add rule name=\"Farpoint host\" dir=in action=allow profile=private,domain";
    char exe[MAX_PATH * 3];
    std::snprintf(exe, sizeof exe, "%ls", exe_path().c_str());
    return std::system((base + " localport=" + p + " protocol=TCP >nul").c_str()) == 0 &&
           std::system((base + " localport=" + p + " protocol=UDP >nul").c_str()) == 0 &&
           std::system((base + " program=\"" + exe + "\" protocol=UDP >nul").c_str()) == 0;
}

inline int install(const std::wstring& args, int port) {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS);
    if (!scm) { std::fprintf(stderr, "farpoint-host: service manager: error %lu (run as administrator)\n", GetLastError()); return 1; }
    std::wstring bin = L"\"" + exe_path() + L"\" --service" + (args.empty() ? L"" : L" " + args);
    SC_HANDLE s = OpenServiceW(scm, kName, SERVICE_ALL_ACCESS);
    if (s) {   // an update: new path and arguments, restarted below
        SERVICE_STATUS st;
        ControlService(s, SERVICE_CONTROL_STOP, &st);
        for (int i = 0; i < 100 && QueryServiceStatus(s, &st) && st.dwCurrentState != SERVICE_STOPPED; ++i) Sleep(100);
        ChangeServiceConfigW(s, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, bin.c_str(), nullptr, nullptr,
                             nullptr, nullptr, nullptr, L"Farpoint host");
    } else {
        s = CreateServiceW(scm, kName, L"Farpoint host", SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START,
                           SERVICE_ERROR_NORMAL, bin.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr);
    }
    if (!s) { std::fprintf(stderr, "farpoint-host: create service: error %lu\n", GetLastError()); CloseServiceHandle(scm); return 1; }
    SERVICE_DESCRIPTIONW d{const_cast<wchar_t*>(L"Streams this PC's displays, sound and input to Farpoint clients (Farstation).")};
    ChangeServiceConfig2W(s, SERVICE_CONFIG_DESCRIPTION, &d);
    SC_ACTION actions[3] = {{SC_ACTION_RESTART, 5000}, {SC_ACTION_RESTART, 5000}, {SC_ACTION_RESTART, 30000}};
    SERVICE_FAILURE_ACTIONSW fa{86400, nullptr, nullptr, 3, actions};
    ChangeServiceConfig2W(s, SERVICE_CONFIG_FAILURE_ACTIONS, &fa);
    bool fw = firewall(true, port);
    bool started = StartServiceW(s, 0, nullptr) || GetLastError() == ERROR_SERVICE_ALREADY_RUNNING;
    std::string fwmsg = fw ? "open (TCP+UDP " + std::to_string(port) + ", private networks)" : std::string("rule failed");
    std::printf("Farpoint host service installed%s; firewall %s\n", started ? " and started" : " (start failed)", fwmsg.c_str());
    CloseServiceHandle(s);
    CloseServiceHandle(scm);
    return started ? 0 : 1;
}

inline int uninstall() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS);
    if (!scm) { std::fprintf(stderr, "farpoint-host: service manager: error %lu (run as administrator)\n", GetLastError()); return 1; }
    SC_HANDLE s = OpenServiceW(scm, kName, SERVICE_ALL_ACCESS);
    if (s) {
        SERVICE_STATUS st;
        ControlService(s, SERVICE_CONTROL_STOP, &st);
        for (int i = 0; i < 100 && QueryServiceStatus(s, &st) && st.dwCurrentState != SERVICE_STOPPED; ++i) Sleep(100);
        DeleteService(s);
        CloseServiceHandle(s);
    }
    CloseServiceHandle(scm);
    firewall(false, 0);
    std::printf("Farpoint host service removed\n");
    return 0;
}

}  // namespace svc
