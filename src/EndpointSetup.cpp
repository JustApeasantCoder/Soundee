// Endpoint attachment uses the same backup/preservation implementation as
// Equalizer APO's Device Selector. Attachment does not restart Windows audio;
// --restart-audio does that as a separate, explicit request.
#include "stdafx.h"
#include "DeviceAPOInfo.h"
#include "helpers/RegistryHelper.h"
#include <objbase.h>

namespace {
bool isElevated() {
    HANDLE token = nullptr; TOKEN_ELEVATION elevation {}; DWORD size = 0;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    const bool elevated = GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size)
        && elevation.TokenIsElevated;
    CloseHandle(token); return elevated;
}
struct ServiceHandle {
    SC_HANDLE handle = nullptr;
    explicit ServiceHandle(SC_HANDLE value = nullptr) : handle(value) {}
    ServiceHandle(const ServiceHandle&) = delete; ServiceHandle& operator=(const ServiceHandle&) = delete;
    ~ServiceHandle() { if (handle) CloseServiceHandle(handle); }
};
bool waitForState(SC_HANDLE service, DWORD wanted, ULONGLONG timeoutMs = 20000) {
    const auto deadline = GetTickCount64() + timeoutMs;
    for (;;) {
        SERVICE_STATUS_PROCESS status {}; DWORD needed = 0;
        if (!QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&status), sizeof(status), &needed)) return false;
        if (status.dwCurrentState == wanted) return true;
        // A start that fails moves the service back to stopped.
        if (wanted == SERVICE_RUNNING && status.dwCurrentState == SERVICE_STOPPED) return false;
        if (GetTickCount64() >= deadline) return false;
        Sleep(150);
    }
}
bool stopService(SC_HANDLE manager, const std::wstring& name) {
    ServiceHandle service(OpenServiceW(manager, name.c_str(), SERVICE_STOP | SERVICE_QUERY_STATUS));
    if (!service.handle) return false;
    SERVICE_STATUS status {};
    if (!ControlService(service.handle, SERVICE_CONTROL_STOP, &status) && GetLastError() != ERROR_SERVICE_NOT_ACTIVE) return false;
    return waitForState(service.handle, SERVICE_STOPPED);
}
bool startService(SC_HANDLE manager, const std::wstring& name) {
    ServiceHandle service(OpenServiceW(manager, name.c_str(), SERVICE_START | SERVICE_QUERY_STATUS));
    if (!service.handle) return false;
    if (!StartServiceW(service.handle, 0, nullptr) && GetLastError() != ERROR_SERVICE_ALREADY_RUNNING) return false;
    return waitForState(service.handle, SERVICE_RUNNING);
}
// Restarts Windows Audio Endpoint Builder and every running service that
// depends on it (Windows Audio, and any third-party audio service). This
// reloads endpoint effects, including a newly attached Equalizer APO.
// Every service that was stopped is started again, even after a failure.
int restartWindowsAudio() {
    ServiceHandle manager(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT));
    if (!manager.handle) return 8;
    const std::wstring builder = L"AudioEndpointBuilder", audio = L"Audiosrv";
    std::vector<std::wstring> dependents; // in stop order
    {
        ServiceHandle service(OpenServiceW(manager.handle, builder.c_str(), SERVICE_ENUMERATE_DEPENDENTS));
        if (!service.handle) return 8;
        DWORD needed = 0, count = 0;
        if (!EnumDependentServicesW(service.handle, SERVICE_ACTIVE, nullptr, 0, &needed, &count) && GetLastError() == ERROR_MORE_DATA) {
            std::vector<BYTE> buffer(needed);
            auto* entries = reinterpret_cast<ENUM_SERVICE_STATUSW*>(buffer.data());
            if (EnumDependentServicesW(service.handle, SERVICE_ACTIVE, entries, needed, &needed, &count))
                for (DWORD i = 0; i < count; ++i) dependents.emplace_back(entries[i].lpServiceName);
        }
    }
    bool succeeded = true;
    std::vector<std::wstring> stopped;
    for (const auto& name : dependents) {
        if (stopService(manager.handle, name)) stopped.push_back(name); else { succeeded = false; break; }
    }
    if (succeeded) succeeded = stopService(manager.handle, builder);
    if (!startService(manager.handle, builder)) succeeded = false;
    // EnumDependentServices lists services in reverse start order.
    for (auto name = stopped.rbegin(); name != stopped.rend(); ++name)
        if (!startService(manager.handle, *name)) succeeded = false;
    // Windows Audio must run afterwards, even if it was not running before.
    if (!startService(manager.handle, audio)) succeeded = false;
    return succeeded ? 0 : 8;
}
}

int wmain(int argc, wchar_t** argv) {
    if (argc == 2 && std::wstring(argv[1]) == L"--restart-audio") return isElevated() ? restartWindowsAudio() : 3;
    if (argc != 3 || std::wstring(argv[1]) != L"--attach") return 2;
    const std::wstring guidText = argv[2]; GUID guid {};
    if (guidText.size() != 38 || guidText.front() != L'{' || guidText.back() != L'}'
        || FAILED(CLSIDFromString(guidText.c_str(), &guid))) return 2;
    if (!isElevated()) return 3;
    const auto initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    int result = 0;
    try {
        if (!RegistryHelper::keyExists(APP_REGPATH)
            || !RegistryHelper::keyExists(L"HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\MMDevices\\Audio\\Render\\" + guidText))
            result = 4;
        else {
            DeviceAPOInfo info;
            if (!info.load(guidText) || info.isInput() || info.isDisabled() || info.isUnplugged()) result = 4;
            else if (info.isInstalled()) result = info.isEnhancementsDisabled() ? 5 : 0;
            else if (!DeviceAPOInfo::checkAPORegistration(false)) result = 6;
            else {
                // Keep both of the driver's original processing objects in the chain.
                info.getSelectedInstallState() = info.getCurrentInstallState();
                try { info.install(); }
                catch (...) {
                    // The loaded object retains the original APO identities even
                    // if installation stopped partway through writing the keys.
                    try { info.uninstall(); } catch (...) { return 9; }
                    throw;
                }
                DeviceAPOInfo verified;
                if (verified.load(guidText) && verified.isInstalled()) result = 10;
                else {
                    // Do not report failure while leaving the endpoint modified.
                    try { info.uninstall(); result = 7; } catch (...) { result = 9; }
                }
            }
        }
    } catch (const RegistryException&) { result = 7; }
      catch (const DeviceException&) { result = 7; }
      catch (...) { result = 7; }
    if (SUCCEEDED(initialized)) CoUninitialize();
    return result;
}
