#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <fltuser.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "Shared.h"

enum class DriverServiceState {
    Unknown = 0,
    NotInstalled,
    Stopped,
    StartPending,
    StopPending,
    Running
};

struct WatchedFolderItem {
    std::wstring winPath;
    std::wstring ntPath;
    bool includeSubfolders = true;
    bool enabled = true;
};

struct AppEventItem {
    uint64_t id = 0;
    FG_EVENT_TYPE eventType = FgEventCreated;
    DWORD processId = 0;
    bool isDirectory = false;
    uint32_t extraFlags = 0;
    std::string timeLocal;       // HH:MM:SS.mmm
    std::string dateTimeLocal;   // YYYY-MM-DD HH:MM:SS.mmm
    std::string processName;
    std::string pathUtf8;
    std::string newPathUtf8;
};

class DriverController {
public:
    DriverController();
    ~DriverController();

    DriverController(const DriverController&) = delete;
    DriverController& operator=(const DriverController&) = delete;

    std::wstring FindDefaultSysPath() const;
    DriverServiceState QueryServiceState() const;
    static const char* StateToLabel(DriverServiceState state);

    bool InstallDriver(const std::wstring& sysPath, std::string& outError);
    bool StartDriver(std::string& outError);
    bool StopDriver(std::string& outError);
    bool UninstallDriver(std::string& outError);

    bool ConnectPort(std::string& outError);
    void DisconnectPort();
    bool IsPortConnected() const;

    bool SendAddFolder(const std::wstring& winPath, bool includeSubfolders, std::string& outError);
    bool SendRemoveFolder(const std::wstring& winPath, std::string& outError);
    bool SendClearFolders(std::string& outError);
    bool SendSetPaused(bool paused, std::string& outError);
    bool QueryDriverStats(FG_STATS_REPLY& outStats);

    std::wstring DosPathToNtPath(const std::wstring& winPath) const;
    std::wstring NtPathToDosPath(const std::wstring& ntPath) const;

    void DrainIncomingEvents(std::vector<AppEventItem>& outEvents);

    static std::string WideToUtf8(const std::wstring& wstr);
    static std::wstring Utf8ToWide(const std::string& str);
    static std::string FormatLastError(DWORD err);

private:
    struct DriveMapping {
        std::wstring ntPrefix;   // \Device\HarddiskVolume3
        std::wstring dosPrefix;  // C:
    };

    void RefreshDriveMappings();
    void ListenerLoop();
    std::string ResolveProcessName(DWORD pid);
    static void FormatFileTimeLocal(LONGLONG fileTimeUtc, std::string& outTime, std::string& outDateTime);

    HANDLE m_port = INVALID_HANDLE_VALUE;
    HANDLE m_stopEvent = nullptr;
    std::thread m_listenerThread;
    std::atomic<bool> m_connected{ false };

    mutable std::mutex m_driveMutex;
    std::vector<DriveMapping> m_drives;

    std::mutex m_eventMutex;
    std::vector<AppEventItem> m_pendingEvents;
    uint64_t m_nextEventId = 1;

    std::mutex m_procMutex;
    std::unordered_map<DWORD, std::string> m_procCache;
};