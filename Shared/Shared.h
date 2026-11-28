#pragma once

#ifdef _KERNEL_MODE
#include <fltKernel.h>
#else
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#define FG_PORT_NAME            L"\\FolderGuardPort"
#define FG_SERVICE_NAME         L"FolderGuardDriver"
#define FG_ALTITUDE             L"370030"

#define FG_MAX_PATH             520
#define FG_MAX_WATCH_FOLDERS    32

// Додаткові прапори подій
#define FG_FLAG_NONE            0x00000000
#define FG_FLAG_OVERWRITTEN     0x00000001
#define FG_FLAG_MOVED_IN        0x00000002
#define FG_FLAG_MOVED_OUT       0x00000004
#define FG_FLAG_RECYCLE_BIN     0x00000008
#define FG_FLAG_DELETE_ON_CLOSE 0x00000010

typedef enum _FG_EVENT_TYPE {
    FgEventCreated = 1,
    FgEventModified = 2,
    FgEventDeleted = 3,
    FgEventRenamed = 4
} FG_EVENT_TYPE;

typedef enum _FG_CMD_TYPE {
    FgCmdAddFolder = 1,
    FgCmdRemoveFolder = 2,
    FgCmdClearFolders = 3,
    FgCmdSetPaused = 4,
    FgCmdGetStats = 5
} FG_CMD_TYPE;

typedef struct _FG_COMMAND_MSG {
    ULONG Command;                  // FG_CMD_TYPE
    ULONG Flags;                    // AddFolder: 1=subfolders, 0=top-only | SetPaused: 1=pause, 0=run
    WCHAR NtPath[FG_MAX_PATH];      // NT-шлях (\Device\HarddiskVolumeX\...)
} FG_COMMAND_MSG, * PFG_COMMAND_MSG;

typedef struct _FG_STATS_REPLY {
    ULONG    ActiveFolderCount;
    ULONG    IsPaused;
    LONGLONG TotalEventsSent;
    LONGLONG TotalEventsDropped;
} FG_STATS_REPLY, * PFG_STATS_REPLY;

typedef struct _FG_EVENT_RECORD {
    LONGLONG TimestampFileTime;     // UTC FILETIME з високою точністю
    ULONG    EventType;             // FG_EVENT_TYPE
    ULONG    ProcessId;             // PID процесу
    ULONG    IsDirectory;           // 1 = папка, 0 = файл
    ULONG    ExtraFlags;            // FG_FLAG_*
    WCHAR    Path[FG_MAX_PATH];     // NT-шлях файлу/папки
    WCHAR    NewPath[FG_MAX_PATH];  // Новий NT-шлях (для перейменування/переміщення)
} FG_EVENT_RECORD, * PFG_EVENT_RECORD;