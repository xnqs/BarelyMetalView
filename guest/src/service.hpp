#pragma once

#include <string>
#include <vector>

namespace bmv::guest {

constexpr const wchar_t *kDefaultServiceName        = L"BMVDisplaySvc";
constexpr const wchar_t *kDefaultServiceDisplayName = L"BarelyMetalView Display Service";
constexpr const wchar_t *kDefaultServiceDescription =
    L"Captures console desktop output (including Logon, Lock, Ctrl+Alt+Del, and UAC) into BarelyMetalView shared memory.";

/*
 * Installs (or updates) and starts the LocalSystem SERVICE_AUTO_START Windows service.
 * `worker_args` are forwarded verbatim to the Session-N capture worker (e.g. --format nv12).
 */
bool install_service(const std::wstring &service_name,
                     const std::vector<std::wstring> &worker_args);

/* Stops and deletes the Windows service cleanly. */
bool uninstall_service(const std::wstring &service_name);

/*
 * Entry point invoked by the Service Control Manager (--service).
 * Spawns and supervises `bmv-guest.exe --worker` as LocalSystem inside the active
 * console session (WTSGetActiveConsoleSessionId), respawning automatically on
 * console session changes (Logon, Fast User Switching, Logoff).
 */
int run_service_dispatcher(const std::wstring &service_name,
                           const std::vector<std::wstring> &worker_args);

} /* namespace bmv::guest */
