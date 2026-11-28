#include "DriverController.h"

#include <algorithm>
#include <cstdio>
#include <cwctype>

#pragma pack(push, 8)
struct FG_USER_MESSAGE {
    FILTER_MESSAGE_HEADER MessageHeader;
    FG_EVENT_RECORD       Record;
};
#pragma pack(pop)

namespace {
    bool WriteRegString(HKEY root, const wchar_t* subKey, const wchar_t* name, const wchar_t* value) {
        HKEY hKey = nullptr;
        LONG res = RegCreateKeyExW(root, subKey, 0, nullptr, REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, nullptr, &hKey, nullptr);
        if (res != ERROR_SUCCESS) return false;
        DWORD bytes = static_cast<DWORD>((wcslen(value) + 1) * sizeof(wchar_t));
        res = RegSetValueExW(hKey, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(value), bytes);
        RegCloseKey(hKey);
        return res == ERROR_SUCCESS;
    }

    bool WriteRegDword(HKEY root, const wchar_t* subKey, const wchar_t* name, DWORD value) {
        HKEY hKey = nullptr;
        LONG res = RegCreateKeyExW(root, subKey, 0, nullptr, REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, nullptr, &hKey, nullptr);
        if (res != ERROR_SUCCESS) return false;
        res = RegSetValueExW(hKey, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value), sizeof(DWORD));
        RegCloseKey(hKey);
        return res == ERROR_SUCCESS;
    }

    bool EqualsInsensitivePrefix(const std::wstring& full, const std::wstring& prefix) {
        if (full.size() < prefix.size()) return false;
        return _wcsnicmp(full.c_str(), prefix.c_str(), prefix.size()) == 0;
    }

    std::wstring NormalizeWinPath(std::wstring path) {
        while (path.size() > 3 && (path.back() == L'\\' || path.back() == L'/')) {
            path.pop_back();
        }
        if (path.size() == 2 && path[1] == L':') {
            path.push_back(L'\\');
        }
        return path;
    }
}

DriverController::DriverController() {
    m_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    RefreshDriveMappings();
}

DriverController::~DriverController() {
    DisconnectPort();
    if (m_stopEvent) {
        CloseHandle(m_stopEvent);
        m_stopEvent = nullptr;
    }
}

std::string DriverController::WideToUtf8(const std::wstring& wstr) {
    if (wstr.empty()) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, wstr.c_str(), static_cast<int>(wstr.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(needed, '\0');
    WideCharToMultiByte(CP_UTF8, 0, wstr.c_str(), static_cast<int>(wstr.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

std::wstring DriverController::Utf8ToWide(const std::string& str) {
    if (str.empty()) return {};
    int needed = MultiByteToWideChar(CP_UTF8, 0, str.c_str(), static_cast<int>(str.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(needed, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, str.c_str(), static_cast<int>(str.size()), out.data(), needed);
    return out;
}

std::string DriverController::FormatLastError(DWORD err) {
    LPWSTR buf = nullptr;
    DWORD len = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, err, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPWSTR>(&buf), 0, nullptr);
    std::string result;
    if (len > 0 && buf) {
        std::wstring ws(buf, len);
        while (!ws.empty() && (ws.back() == L'\r' || ws.back() == L'\n')) ws.pop_back();
        result = WideToUtf8(ws) + " (0x" + [](DWORD e) {
            char b[16];
            snprintf(b, sizeof(b), "%08lX", e);
            return std::string(b);
            }(err)+")";
        LocalFree(buf);
    }
    else {
        char b[32];
        snprintf(b, sizeof(b), "Error %lu (0x%08lX)", err, err);
        result = b;
    }
    return result;
}

std::wstring DriverController::FindDefaultSysPath() const {
    wchar_t exePath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::wstring dir(exePath);
    size_t pos = dir.find_last_of(L"\\/");
    if (pos != std::wstring::npos) {
        dir.resize(pos + 1);
    }
    std::wstring candidate = dir + L"FolderGuardDriver.sys";
    if (GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return candidate;
    }
    std::wstring nested = dir + L"FolderGuardDriver\\FolderGuardDriver.sys";
    if (GetFileAttributesW(nested.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return nested;
    }
    return candidate;
}

DriverServiceState DriverController::QueryServiceState() const {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return DriverServiceState::Unknown;

    SC_HANDLE svc = OpenServiceW(scm, FG_SERVICE_NAME, SERVICE_QUERY_STATUS);
    if (!svc) {
        DWORD err = GetLastError();
        CloseServiceHandle(scm);
        return (err == ERROR_SERVICE_DOES_NOT_EXIST) ? DriverServiceState::NotInstalled : DriverServiceState::Unknown;
    }

    SERVICE_STATUS_PROCESS ssp{};
    DWORD needed = 0;
    DriverServiceState state = DriverServiceState::Unknown;
    if (QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp), sizeof(ssp), &needed)) {
        switch (ssp.dwCurrentState) {
        case SERVICE_STOPPED:       state = DriverServiceState::Stopped; break;
        case SERVICE_START_PENDING: state = DriverServiceState::StartPending; break;
        case SERVICE_STOP_PENDING:  state = DriverServiceState::StopPending; break;
        case SERVICE_RUNNING:       state = DriverServiceState::Running; break;
        default:                    state = DriverServiceState::Unknown; break;
        }
    }
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return state;
}

const char* DriverController::StateToLabel(DriverServiceState state) {
    switch (state) {
    case DriverServiceState::NotInstalled: return "Не встановлено";
    case DriverServiceState::Stopped:      return "Зупинено";
    case DriverServiceState::StartPending: return "Запускається...";
    case DriverServiceState::StopPending:  return "Зупиняється...";
    case DriverServiceState::Running:      return "Працює в ядрі";
    default:                               return "Невідомо";
    }
}

bool DriverController::InstallDriver(const std::wstring& sysPath, std::string& outError) {
    if (GetFileAttributesW(sysPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        outError = "Файл драйвера не знайдено: " + WideToUtf8(sysPath);
        return false;
    }

    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CREATE_SERVICE);
    if (!scm) {
        outError = "Не вдалося відкрити SCM: " + FormatLastError(GetLastError());
        return false;
    }

    SC_HANDLE svc = CreateServiceW(
        scm,
        FG_SERVICE_NAME,
        L"FolderGuard File System Minifilter",
        SERVICE_ALL_ACCESS,
        SERVICE_FILE_SYSTEM_DRIVER,
        SERVICE_DEMAND_START,
        SERVICE_ERROR_NORMAL,
        sysPath.c_str(),
        L"FSFilter Activity Monitor",
        nullptr,
        L"FltMgr\0",
        nullptr,
        nullptr
    );

    if (!svc) {
        DWORD err = GetLastError();
        if (err == ERROR_SERVICE_EXISTS) {
            svc = OpenServiceW(scm, FG_SERVICE_NAME, SERVICE_CHANGE_CONFIG);
            if (svc) {
                ChangeServiceConfigW(
                    svc,
                    SERVICE_FILE_SYSTEM_DRIVER,
                    SERVICE_DEMAND_START,
                    SERVICE_ERROR_NORMAL,
                    sysPath.c_str(),
                    L"FSFilter Activity Monitor",
                    nullptr,
                    L"FltMgr\0",
                    nullptr,
                    nullptr,
                    L"FolderGuard File System Minifilter"
                );
            }
        }
        else {
            outError = "Помилка CreateServiceW: " + FormatLastError(err);
            CloseServiceHandle(scm);
            return false;
        }
    }

    if (svc) CloseServiceHandle(svc);
    CloseServiceHandle(scm);

    const std::wstring baseKey = L"SYSTEM\\CurrentControlSet\\Services\\FolderGuardDriver";
    const std::wstring instKey = baseKey + L"\\Instances";
    const std::wstring defInstKey = instKey + L"\\FolderGuardDriver Instance";
    const std::wstring paramKey = baseKey + L"\\Parameters";
    const std::wstring paramInstKey = paramKey + L"\\Instances";
    const std::wstring paramDefInstKey = paramInstKey + L"\\FolderGuardDriver Instance";

    bool ok = true;
    ok &= WriteRegString(HKEY_LOCAL_MACHINE, instKey.c_str(), L"DefaultInstance", L"FolderGuardDriver Instance");
    ok &= WriteRegString(HKEY_LOCAL_MACHINE, defInstKey.c_str(), L"Altitude", FG_ALTITUDE);
    ok &= WriteRegDword(HKEY_LOCAL_MACHINE, defInstKey.c_str(), L"Flags", 0);

    ok &= WriteRegDword(HKEY_LOCAL_MACHINE, paramKey.c_str(), L"SupportedFeatures", 3);
    ok &= WriteRegString(HKEY_LOCAL_MACHINE, paramInstKey.c_str(), L"DefaultInstance", L"FolderGuardDriver Instance");
    ok &= WriteRegString(HKEY_LOCAL_MACHINE, paramDefInstKey.c_str(), L"Altitude", FG_ALTITUDE);
    ok &= WriteRegDword(HKEY_LOCAL_MACHINE, paramDefInstKey.c_str(), L"Flags", 0);

    if (!ok) {
        outError = "Службу створено, але не вдалося записати параметри Altitude у реєстр.";
        return false;
    }
    return true;
}

bool DriverController::StartDriver(std::string& outError) {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) {
        outError = "OpenSCManagerW: " + FormatLastError(GetLastError());
        return false;
    }

    SC_HANDLE svc = OpenServiceW(scm, FG_SERVICE_NAME, SERVICE_START | SERVICE_QUERY_STATUS);
    if (!svc) {
        outError = "OpenServiceW: " + FormatLastError(GetLastError());
        CloseServiceHandle(scm);
        return false;
    }

    BOOL started = StartServiceW(svc, 0, nullptr);
    DWORD err = GetLastError();
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);

    if (!started && err != ERROR_SERVICE_ALREADY_RUNNING) {
        outError = "Не вдалося запустити драйвер: " + FormatLastError(err);
        return false;
    }
    return true;
}

bool DriverController::StopDriver(std::string& outError) {
    DisconnectPort();

    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) {
        outError = "OpenSCManagerW: " + FormatLastError(GetLastError());
        return false;
    }

    SC_HANDLE svc = OpenServiceW(scm, FG_SERVICE_NAME, SERVICE_STOP | SERVICE_QUERY_STATUS);
    if (!svc) {
        outError = "OpenServiceW: " + FormatLastError(GetLastError());
        CloseServiceHandle(scm);
        return false;
    }

    SERVICE_STATUS status{};
    BOOL ok = ControlService(svc, SERVICE_CONTROL_STOP, &status);
    DWORD err = GetLastError();

    if (ok || err == ERROR_SERVICE_NOT_ACTIVE) {
        for (int i = 0; i < 40; i++) {
            SERVICE_STATUS_PROCESS ssp{};
            DWORD needed = 0;
            if (QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp), sizeof(ssp), &needed)) {
                if (ssp.dwCurrentState == SERVICE_STOPPED) break;
            }
            Sleep(100);
        }
        CloseServiceHandle(svc);
        CloseServiceHandle(scm);
        return true;
    }

    outError = "Не вдалося зупинити драйвер: " + FormatLastError(err);
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return false;
}

bool DriverController::UninstallDriver(std::string& outError) {
    std::string stopErr;
    if (QueryServiceState() == DriverServiceState::Running) {
        if (!StopDriver(stopErr)) {
            outError = stopErr;
            return false;
        }
    }

    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) {
        outError = "OpenSCManagerW: " + FormatLastError(GetLastError());
        return false;
    }

    SC_HANDLE svc = OpenServiceW(scm, FG_SERVICE_NAME, DELETE);
    if (!svc) {
        DWORD err = GetLastError();
        CloseServiceHandle(scm);
        if (err == ERROR_SERVICE_DOES_NOT_EXIST) return true;
        outError = "OpenServiceW: " + FormatLastError(err);
        return false;
    }

    BOOL ok = DeleteService(svc);
    DWORD err = GetLastError();
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);

    if (!ok && err != ERROR_SERVICE_MARKED_FOR_DELETE) {
        outError = "DeleteService: " + FormatLastError(err);
        return false;
    }
    return true;
}

bool DriverController::ConnectPort(std::string& outError) {
    if (m_connected.load()) return true;

    RefreshDriveMappings();
    ResetEvent(m_stopEvent);

    HANDLE hPort = INVALID_HANDLE_VALUE;
    HRESULT hr = FilterConnectCommunicationPort(FG_PORT_NAME, 0, nullptr, 0, nullptr, &hPort);
    if (FAILED(hr) || hPort == INVALID_HANDLE_VALUE) {
        char buf[128];
        snprintf(buf, sizeof(buf), "Не вдалося підключитися до порту драйвера (HRESULT: 0x%08lX)", static_cast<unsigned long>(hr));
        outError = buf;
        return false;
    }

    m_port = hPort;
    m_connected.store(true);
    m_listenerThread = std::thread(&DriverController::ListenerLoop, this);
    return true;
}

void DriverController::DisconnectPort() {
    if (!m_connected.load() && m_port == INVALID_HANDLE_VALUE) return;

    m_connected.store(false);
    if (m_stopEvent) SetEvent(m_stopEvent);
    if (m_port != INVALID_HANDLE_VALUE) {
        CancelIoEx(m_port, nullptr);
    }
    if (m_listenerThread.joinable()) {
        m_listenerThread.join();
    }
    if (m_port != INVALID_HANDLE_VALUE) {
        CloseHandle(m_port);
        m_port = INVALID_HANDLE_VALUE;
    }
}

bool DriverController::IsPortConnected() const {
    return m_connected.load();
}

void DriverController::RefreshDriveMappings() {
    std::vector<DriveMapping> list;
    wchar_t target[MAX_PATH]{};

    for (wchar_t ch = L'A'; ch <= L'Z'; ch++) {
        wchar_t dosDrive[3] = { ch, L':', L'\0' };
        if (QueryDosDeviceW(dosDrive, target, MAX_PATH) > 0) {
            list.push_back({ target, dosDrive });
        }
    }

    std::sort(list.begin(), list.end(), [](const DriveMapping& a, const DriveMapping& b) {
        return a.ntPrefix.size() > b.ntPrefix.size();
        });

    std::lock_guard<std::mutex> lock(m_driveMutex);
    m_drives = std::move(list);
}

std::wstring DriverController::DosPathToNtPath(const std::wstring& winPath) const {
    std::wstring clean = NormalizeWinPath(winPath);
    if (clean.size() >= 2 && clean[1] == L':') {
        std::wstring drive = clean.substr(0, 2);
        std::lock_guard<std::mutex> lock(m_driveMutex);
        for (const auto& d : m_drives) {
            if (_wcsicmp(d.dosPrefix.c_str(), drive.c_str()) == 0) {
                std::wstring rest = clean.substr(2);
                if (rest == L"\\") rest.clear();
                return d.ntPrefix + rest;
            }
        }
    }
    return clean;
}

std::wstring DriverController::NtPathToDosPath(const std::wstring& ntPath) const {
    std::lock_guard<std::mutex> lock(m_driveMutex);
    for (const auto& d : m_drives) {
        if (EqualsInsensitivePrefix(ntPath, d.ntPrefix)) {
            if (ntPath.size() == d.ntPrefix.size()) {
                return d.dosPrefix + L"\\";
            }
            if (ntPath[d.ntPrefix.size()] == L'\\') {
                return d.dosPrefix + ntPath.substr(d.ntPrefix.size());
            }
        }
    }
    return ntPath;
}

bool DriverController::SendAddFolder(const std::wstring& winPath, bool includeSubfolders, std::string& outError) {
    if (!IsPortConnected()) {
        outError = "Порт драйвера не підключено.";
        return false;
    }

    std::wstring nt = DosPathToNtPath(winPath);
    if (nt.size() >= FG_MAX_PATH) {
        outError = "Шлях занадто довгий для буфера ядра.";
        return false;
    }

    FG_COMMAND_MSG cmd{};
    cmd.Command = FgCmdAddFolder;
    cmd.Flags = includeSubfolders ? 1UL : 0UL;
    wcsncpy_s(cmd.NtPath, FG_MAX_PATH, nt.c_str(), _TRUNCATE);

    DWORD bytesReturned = 0;
    HRESULT hr = FilterSendMessage(m_port, &cmd, sizeof(cmd), nullptr, 0, &bytesReturned);
    if (FAILED(hr)) {
        char buf[96];
        snprintf(buf, sizeof(buf), "FilterSendMessage(AddFolder) HRESULT: 0x%08lX", static_cast<unsigned long>(hr));
        outError = buf;
        return false;
    }
    return true;
}

bool DriverController::SendRemoveFolder(const std::wstring& winPath, std::string& outError) {
    if (!IsPortConnected()) return true;

    std::wstring nt = DosPathToNtPath(winPath);
    FG_COMMAND_MSG cmd{};
    cmd.Command = FgCmdRemoveFolder;
    wcsncpy_s(cmd.NtPath, FG_MAX_PATH, nt.c_str(), _TRUNCATE);

    DWORD bytesReturned = 0;
    HRESULT hr = FilterSendMessage(m_port, &cmd, sizeof(cmd), nullptr, 0, &bytesReturned);
    if (FAILED(hr)) {
        char buf[96];
        snprintf(buf, sizeof(buf), "FilterSendMessage(RemoveFolder) HRESULT: 0x%08lX", static_cast<unsigned long>(hr));
        outError = buf;
        return false;
    }
    return true;
}

bool DriverController::SendClearFolders(std::string& outError) {
    if (!IsPortConnected()) return true;

    FG_COMMAND_MSG cmd{};
    cmd.Command = FgCmdClearFolders;
    DWORD bytesReturned = 0;
    HRESULT hr = FilterSendMessage(m_port, &cmd, sizeof(cmd), nullptr, 0, &bytesReturned);
    if (FAILED(hr)) {
        char buf[96];
        snprintf(buf, sizeof(buf), "FilterSendMessage(ClearFolders) HRESULT: 0x%08lX", static_cast<unsigned long>(hr));
        outError = buf;
        return false;
    }
    return true;
}

bool DriverController::SendSetPaused(bool paused, std::string& outError) {
    if (!IsPortConnected()) {
        outError = "Порт драйвера не підключено.";
        return false;
    }

    FG_COMMAND_MSG cmd{};
    cmd.Command = FgCmdSetPaused;
    cmd.Flags = paused ? 1UL : 0UL;
    DWORD bytesReturned = 0;
    HRESULT hr = FilterSendMessage(m_port, &cmd, sizeof(cmd), nullptr, 0, &bytesReturned);
    if (FAILED(hr)) {
        char buf[96];
        snprintf(buf, sizeof(buf), "FilterSendMessage(SetPaused) HRESULT: 0x%08lX", static_cast<unsigned long>(hr));
        outError = buf;
        return false;
    }
    return true;
}

bool DriverController::QueryDriverStats(FG_STATS_REPLY& outStats) {
    if (!IsPortConnected()) return false;

    FG_COMMAND_MSG cmd{};
    cmd.Command = FgCmdGetStats;
    DWORD bytesReturned = 0;
    HRESULT hr = FilterSendMessage(m_port, &cmd, sizeof(cmd), &outStats, sizeof(outStats), &bytesReturned);
    return SUCCEEDED(hr) && bytesReturned == sizeof(FG_STATS_REPLY);
}

std::string DriverController::ResolveProcessName(DWORD pid) {
    if (pid == 0) return "System Idle";
    if (pid == 4) return "System";

    {
        std::lock_guard<std::mutex> lock(m_procMutex);
        auto it = m_procCache.find(pid);
        if (it != m_procCache.end()) {
            return it->second;
        }
    }

    std::string resolved;
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (hProc) {
        wchar_t path[MAX_PATH]{};
        DWORD len = MAX_PATH;
        if (QueryFullProcessImageNameW(hProc, 0, path, &len) && len > 0) {
            std::wstring full(path, len);
            size_t slash = full.find_last_of(L"\\/");
            std::wstring name = (slash != std::wstring::npos) ? full.substr(slash + 1) : full;
            resolved = WideToUtf8(name);
        }
        CloseHandle(hProc);
    }

    if (resolved.empty()) {
        resolved = "PID " + std::to_string(pid);
    }
    else {
        std::lock_guard<std::mutex> lock(m_procMutex);
        if (m_procCache.size() > 512) m_procCache.clear();
        m_procCache[pid] = resolved;
    }
    return resolved;
}

void DriverController::FormatFileTimeLocal(LONGLONG fileTimeUtc, std::string& outTime, std::string& outDateTime) {
    FILETIME ftUtc{};
    ftUtc.dwLowDateTime = static_cast<DWORD>(fileTimeUtc & 0xFFFFFFFFULL);
    ftUtc.dwHighDateTime = static_cast<DWORD>((static_cast<ULONGLONG>(fileTimeUtc) >> 32) & 0xFFFFFFFFULL);

    FILETIME ftLocal{};
    SYSTEMTIME st{};
    FileTimeToLocalFileTime(&ftUtc, &ftLocal);
    FileTimeToSystemTime(&ftLocal, &st);

    char tBuf[32];
    snprintf(tBuf, sizeof(tBuf), "%02u:%02u:%02u.%03u", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    outTime = tBuf;

    char dtBuf[48];
    snprintf(dtBuf, sizeof(dtBuf), "%04u-%02u-%02u %02u:%02u:%02u.%03u",
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    outDateTime = dtBuf;
}

void DriverController::ListenerLoop() {
    HANDLE hIoEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!hIoEvent) {
        m_connected.store(false);
        return;
    }

    FG_USER_MESSAGE msg{};

    while (m_connected.load()) {
        RtlZeroMemory(&msg, sizeof(msg));
        ResetEvent(hIoEvent);

        OVERLAPPED ov{};
        ov.hEvent = hIoEvent;

        HRESULT hr = FilterGetMessage(m_port, &msg.MessageHeader, sizeof(msg), &ov);
        if (hr == HRESULT_FROM_WIN32(ERROR_IO_PENDING)) {
            HANDLE handles[2] = { m_stopEvent, hIoEvent };
            DWORD wait = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
            if (wait != WAIT_OBJECT_0 + 1) {
                CancelIoEx(m_port, &ov);
                break;
            }
            DWORD transferred = 0;
            if (!GetOverlappedResult(m_port, &ov, &transferred, FALSE)) {
                DWORD err = GetLastError();
                if (err == ERROR_OPERATION_ABORTED || err == ERROR_INVALID_HANDLE || err == ERROR_PIPE_NOT_CONNECTED) {
                    break;
                }
                continue;
            }
        }
        else if (FAILED(hr)) {
            break;
        }

        msg.Record.Path[FG_MAX_PATH - 1] = L'\0';
        msg.Record.NewPath[FG_MAX_PATH - 1] = L'\0';

        AppEventItem item;
        item.eventType = static_cast<FG_EVENT_TYPE>(msg.Record.EventType);
        item.processId = msg.Record.ProcessId;
        item.isDirectory = (msg.Record.IsDirectory != 0);
        item.extraFlags = msg.Record.ExtraFlags;
        FormatFileTimeLocal(msg.Record.TimestampFileTime, item.timeLocal, item.dateTimeLocal);
        item.processName = ResolveProcessName(msg.Record.ProcessId);

        std::wstring dosPath = NtPathToDosPath(msg.Record.Path);
        item.pathUtf8 = WideToUtf8(dosPath);

        if (msg.Record.NewPath[0] != L'\0') {
            std::wstring dosNew = NtPathToDosPath(msg.Record.NewPath);
            item.newPathUtf8 = WideToUtf8(dosNew);
        }

        {
            std::lock_guard<std::mutex> lock(m_eventMutex);
            item.id = m_nextEventId++;
            m_pendingEvents.push_back(std::move(item));
        }
    }

    CloseHandle(hIoEvent);
    m_connected.store(false);
}

void DriverController::DrainIncomingEvents(std::vector<AppEventItem>& outEvents) {
    std::lock_guard<std::mutex> lock(m_eventMutex);
    if (m_pendingEvents.empty()) return;
    outEvents.insert(
        outEvents.end(),
        std::make_move_iterator(m_pendingEvents.begin()),
        std::make_move_iterator(m_pendingEvents.end())
    );
    m_pendingEvents.clear();
}