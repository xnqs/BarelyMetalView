#include "service.hpp"

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace bmv::guest {

namespace {

std::wstring              g_service_name;
std::vector<std::wstring> g_worker_args;
SERVICE_STATUS_HANDLE     g_status_handle = nullptr;
SERVICE_STATUS            g_service_status{};
HANDLE                    g_stop_event    = nullptr;
HANDLE                    g_session_event = nullptr;

std::wstring quote_arg(const std::wstring &arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\"") == std::wstring::npos) {
        return arg;
    }
    std::wstring out = L"\"";
    for (wchar_t ch : arg) {
        if (ch == L'"') {
            out += L"\\\"";
        } else {
            out += ch;
        }
    }
    out += L"\"";
    return out;
}

std::wstring get_self_exe_path() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) {
            return {};
        }
        if (len < buf.size() - 1) {
            buf.resize(len);
            return buf;
        }
        buf.resize(buf.size() * 2);
    }
}

void report_service_status(DWORD state, DWORD exit_code = NO_ERROR, DWORD wait_hint = 0) {
    static DWORD checkpoint = 1;
    g_service_status.dwCurrentState  = state;
    g_service_status.dwWin32ExitCode = exit_code;
    g_service_status.dwWaitHint      = wait_hint;

    if (state == SERVICE_START_PENDING) {
        g_service_status.dwControlsAccepted = 0;
    } else {
        g_service_status.dwControlsAccepted =
            SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_SESSIONCHANGE;
    }

    if (state == SERVICE_RUNNING || state == SERVICE_STOPPED) {
        g_service_status.dwCheckPoint = 0;
    } else {
        g_service_status.dwCheckPoint = checkpoint++;
    }

    if (g_status_handle != nullptr) {
        SetServiceStatus(g_status_handle, &g_service_status);
    }
}

DWORD WINAPI service_ctrl_handler(DWORD control,
                                  DWORD event_type,
                                  LPVOID /*event_data*/,
                                  LPVOID /*context*/) {
    switch (control) {
        case SERVICE_CONTROL_STOP:
        case SERVICE_CONTROL_SHUTDOWN:
            report_service_status(SERVICE_STOP_PENDING, NO_ERROR, 4000);
            if (g_stop_event != nullptr) {
                SetEvent(g_stop_event);
            }
            return NO_ERROR;

        case SERVICE_CONTROL_SESSIONCHANGE:
            if (event_type == WTS_CONSOLE_CONNECT ||
                event_type == WTS_CONSOLE_DISCONNECT ||
                event_type == WTS_SESSION_LOGON ||
                event_type == WTS_SESSION_LOGOFF) {
                if (g_session_event != nullptr) {
                    SetEvent(g_session_event);
                }
            }
            return NO_ERROR;

        case SERVICE_CONTROL_INTERROGATE:
            return NO_ERROR;

        default:
            return ERROR_CALL_NOT_IMPLEMENTED;
    }
}

struct WorkerHandle {
    HANDLE process    = nullptr;
    HANDLE stop_event = nullptr;
    DWORD  session_id = 0xFFFFFFFFu;
};

void stop_worker(WorkerHandle &w) {
    if (w.stop_event != nullptr) {
        SetEvent(w.stop_event);
    }
    if (w.process != nullptr) {
        if (WaitForSingleObject(w.process, 2500) == WAIT_TIMEOUT) {
            TerminateProcess(w.process, 0);
            WaitForSingleObject(w.process, 1000);
        }
        CloseHandle(w.process);
        w.process = nullptr;
    }
    if (w.stop_event != nullptr) {
        CloseHandle(w.stop_event);
        w.stop_event = nullptr;
    }
    w.session_id = 0xFFFFFFFFu;
}

bool spawn_worker_in_session(DWORD target_session, uint64_t generation, WorkerHandle &out) {
    stop_worker(out);

    const std::wstring exe = get_self_exe_path();
    if (exe.empty()) {
        return false;
    }

    HANDLE self_tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(),
                          TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ASSIGN_PRIMARY | TOKEN_ADJUST_SESSIONID,
                          &self_tok)) {
        return false;
    }

    HANDLE dup_tok = nullptr;
    const BOOL dup_ok = DuplicateTokenEx(
        self_tok,
        MAXIMUM_ALLOWED,
        nullptr,
        SecurityIdentification,
        TokenPrimary,
        &dup_tok);
    CloseHandle(self_tok);
    if (!dup_ok) {
        return false;
    }

    if (!SetTokenInformation(dup_tok, TokenSessionId, &target_session, sizeof(target_session))) {
        CloseHandle(dup_tok);
        return false;
    }

    /* Cross-session Global\ named event for graceful worker shutdown & header zeroing */
    const std::wstring stop_name =
        L"Global\\BMVStop_" + std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(generation);
    HANDLE stop_evt = CreateEventW(nullptr, TRUE, FALSE, stop_name.c_str());
    if (stop_evt == nullptr) {
        CloseHandle(dup_tok);
        return false;
    }

    std::wstring cmd = quote_arg(exe) + L" --worker --stop-event " + quote_arg(stop_name);
    for (const auto &arg : g_worker_args) {
        cmd += L" " + quote_arg(arg);
    }

    std::vector<wchar_t> cmd_mut(cmd.begin(), cmd.end());
    cmd_mut.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb        = sizeof(si);
    si.lpDesktop = const_cast<LPWSTR>(L"winsta0\\default");

    PROCESS_INFORMATION pi{};
    const DWORD create_flags = CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT;
    const BOOL ok = CreateProcessAsUserW(
        dup_tok,
        exe.c_str(),
        cmd_mut.data(),
        nullptr,
        nullptr,
        FALSE,
        create_flags,
        nullptr,
        nullptr,
        &si,
        &pi);
    CloseHandle(dup_tok);

    if (!ok) {
        CloseHandle(stop_evt);
        return false;
    }

    CloseHandle(pi.hThread);
    out.process    = pi.hProcess;
    out.stop_event = stop_evt;
    out.session_id = target_session;
    return true;
}

void WINAPI service_main(DWORD /*argc*/, LPWSTR * /*argv*/) {
    g_service_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_status_handle = RegisterServiceCtrlHandlerExW(
        g_service_name.c_str(), service_ctrl_handler, nullptr);
    if (g_status_handle == nullptr) {
        return;
    }

    report_service_status(SERVICE_START_PENDING, NO_ERROR, 3000);

    g_stop_event    = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_session_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (g_stop_event == nullptr || g_session_event == nullptr) {
        report_service_status(SERVICE_STOPPED, GetLastError());
        return;
    }

    report_service_status(SERVICE_RUNNING);

    WorkerHandle worker{};
    uint64_t generation = 0;

    while (WaitForSingleObject(g_stop_event, 0) != WAIT_OBJECT_0) {
        const DWORD active_sid = WTSGetActiveConsoleSessionId();
        if (active_sid == 0xFFFFFFFFu) {
            HANDLE waits[2] = {g_stop_event, g_session_event};
            WaitForMultipleObjects(2, waits, FALSE, 250);
            continue;
        }

        if (worker.process == nullptr || worker.session_id != active_sid) {
            stop_worker(worker);
            ++generation;
            if (!spawn_worker_in_session(active_sid, generation, worker)) {
                WaitForSingleObject(g_stop_event, 500);
                continue;
            }
        }

        HANDLE waits[3] = {g_stop_event, g_session_event, worker.process};
        const DWORD res = WaitForMultipleObjects(3, waits, FALSE, 1000);
        if (res == WAIT_OBJECT_0) {
            break; /* Service stop requested */
        }
        if (res == WAIT_OBJECT_0 + 2) {
            /* Worker exited unexpectedly; clean up and respawn after brief backoff */
            stop_worker(worker);
            WaitForSingleObject(g_stop_event, 500);
        }
        /* WAIT_OBJECT_0 + 1 or WAIT_TIMEOUT: loop re-checks WTSGetActiveConsoleSessionId() */
    }

    stop_worker(worker);

    if (g_session_event != nullptr) {
        CloseHandle(g_session_event);
        g_session_event = nullptr;
    }
    if (g_stop_event != nullptr) {
        CloseHandle(g_stop_event);
        g_stop_event = nullptr;
    }

    report_service_status(SERVICE_STOPPED);
}

} /* namespace */

bool install_service(const std::wstring &service_name,
                     const std::vector<std::wstring> &worker_args) {
    const std::wstring exe = get_self_exe_path();
    if (exe.empty()) {
        std::fprintf(stderr, "[bmv-guest] Failed to resolve executable path.\n");
        return false;
    }

    std::wstring bin_path = quote_arg(exe) + L" --service --service-name " + quote_arg(service_name);
    for (const auto &arg : worker_args) {
        bin_path += L" " + quote_arg(arg);
    }

    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CREATE_SERVICE);
    if (scm == nullptr) {
        std::fprintf(stderr,
                     "[bmv-guest] OpenSCManager failed (err=%lu). Run from an Administrator terminal.\n",
                     GetLastError());
        return false;
    }

    /* Update existing service if already installed */
    SC_HANDLE svc = OpenServiceW(scm, service_name.c_str(), SERVICE_ALL_ACCESS);
    if (svc != nullptr) {
        SERVICE_STATUS st{};
        ControlService(svc, SERVICE_CONTROL_STOP, &st);
        Sleep(500);
        if (!ChangeServiceConfigW(
                svc,
                SERVICE_WIN32_OWN_PROCESS,
                SERVICE_AUTO_START,
                SERVICE_ERROR_NORMAL,
                bin_path.c_str(),
                nullptr, nullptr, nullptr, nullptr, nullptr,
                kDefaultServiceDisplayName)) {
            std::fprintf(stderr, "[bmv-guest] ChangeServiceConfig failed (err=%lu)\n", GetLastError());
            CloseServiceHandle(svc);
            CloseServiceHandle(scm);
            return false;
        }
    } else {
        svc = CreateServiceW(
            scm,
            service_name.c_str(),
            kDefaultServiceDisplayName,
            SERVICE_ALL_ACCESS,
            SERVICE_WIN32_OWN_PROCESS,
            SERVICE_AUTO_START,
            SERVICE_ERROR_NORMAL,
            bin_path.c_str(),
            nullptr,
            nullptr,
            nullptr,
            nullptr, /* LocalSystem */
            nullptr);
        if (svc == nullptr) {
            std::fprintf(stderr, "[bmv-guest] CreateService failed (err=%lu)\n", GetLastError());
            CloseServiceHandle(scm);
            return false;
        }
    }

    SERVICE_DESCRIPTIONW desc{};
    desc.lpDescription = const_cast<LPWSTR>(kDefaultServiceDescription);
    ChangeServiceConfig2W(svc, SERVICE_CONFIG_DESCRIPTION, &desc);

    SC_ACTION actions[3] = {
        {SC_ACTION_RESTART, 500},
        {SC_ACTION_RESTART, 1000},
        {SC_ACTION_RESTART, 2000}
    };
    SERVICE_FAILURE_ACTIONSW fa{};
    fa.dwResetPeriod = 60;
    fa.cActions      = 3;
    fa.lpsaActions   = actions;
    ChangeServiceConfig2W(svc, SERVICE_CONFIG_FAILURE_ACTIONS, &fa);

    if (!StartServiceW(svc, 0, nullptr)) {
        const DWORD err = GetLastError();
        if (err != ERROR_SERVICE_ALREADY_RUNNING) {
            std::fprintf(stderr, "[bmv-guest] Service installed, but StartService failed (err=%lu)\n", err);
            CloseServiceHandle(svc);
            CloseServiceHandle(scm);
            return false;
        }
    }

    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    std::wprintf(L"[bmv-guest] Installed & started LocalSystem auto-start service '%ls'.\n"
                 L"            Binary: %ls\n",
                 service_name.c_str(), exe.c_str());
    return true;
}

bool uninstall_service(const std::wstring &service_name) {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (scm == nullptr) {
        std::fprintf(stderr,
                     "[bmv-guest] OpenSCManager failed (err=%lu). Run from an Administrator terminal.\n",
                     GetLastError());
        return false;
    }

    SC_HANDLE svc = OpenServiceW(scm, service_name.c_str(), SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE);
    if (svc == nullptr) {
        std::fprintf(stderr, "[bmv-guest] OpenService failed (err=%lu)\n", GetLastError());
        CloseServiceHandle(scm);
        return false;
    }

    SERVICE_STATUS st{};
    if (ControlService(svc, SERVICE_CONTROL_STOP, &st)) {
        for (int i = 0; i < 20; ++i) {
            if (!QueryServiceStatus(svc, &st) || st.dwCurrentState == SERVICE_STOPPED) {
                break;
            }
            Sleep(250);
        }
    }

    const BOOL ok = DeleteService(svc);
    if (!ok) {
        std::fprintf(stderr, "[bmv-guest] DeleteService failed (err=%lu)\n", GetLastError());
    } else {
        std::wprintf(L"[bmv-guest] Stopped and removed service '%ls'.\n", service_name.c_str());
    }

    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return ok != FALSE;
}

int run_service_dispatcher(const std::wstring &service_name,
                           const std::vector<std::wstring> &worker_args) {
    g_service_name = service_name;
    g_worker_args  = worker_args;

    std::vector<wchar_t> name_mut(service_name.begin(), service_name.end());
    name_mut.push_back(L'\0');

    SERVICE_TABLE_ENTRYW table[] = {
        {name_mut.data(), service_main},
        {nullptr, nullptr}
    };

    if (!StartServiceCtrlDispatcherW(table)) {
        std::fprintf(stderr,
                     "[bmv-guest] StartServiceCtrlDispatcher failed (err=%lu). "
                     "(--service is started by Windows SCM, not interactively.)\n",
                     GetLastError());
        return 1;
    }
    return 0;
}

} /* namespace bmv::guest */
