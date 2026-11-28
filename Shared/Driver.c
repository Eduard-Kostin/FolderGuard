#include <fltKernel.h>
#include <dontuse.h>
#include <suppress.h>
#include "Shared.h"

#define FG_POOL_TAG 'dGrF'

typedef struct _FG_WATCH_ENTRY {
    BOOLEAN Active;
    BOOLEAN IncludeSubfolders;
    USHORT  LengthChars;
    WCHAR   Path[FG_MAX_PATH];
} FG_WATCH_ENTRY, * PFG_WATCH_ENTRY;

typedef struct _FG_GLOBALS {
    PFLT_FILTER    FilterHandle;
    PFLT_PORT      ServerPort;
    PFLT_PORT      ClientPort;
    ERESOURCE      WatchLock;
    FG_WATCH_ENTRY WatchList[FG_MAX_WATCH_FOLDERS];
    ULONG          WatchCount;
    volatile LONG  IsPaused;
    volatile LONG64 EventsSent;
    volatile LONG64 EventsDropped;
} FG_GLOBALS, * PFG_GLOBALS;

FG_GLOBALS g_Globals;

DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath);
NTSTATUS FgFilterUnload(_In_ FLT_FILTER_UNLOAD_FLAGS Flags);
NTSTATUS FgInstanceSetup(
    _In_ PCFLT_RELATED_OBJECTS FltObjects,
    _In_ FLT_INSTANCE_SETUP_FLAGS Flags,
    _In_ DEVICE_TYPE VolumeDeviceType,
    _In_ FLT_FILESYSTEM_TYPE VolumeFilesystemType
);

NTSTATUS FgConnectNotify(
    _In_ PFLT_PORT ClientPort,
    _In_opt_ PVOID ServerPortCookie,
    _In_reads_bytes_opt_(SizeOfContext) PVOID ConnectionContext,
    _In_ ULONG SizeOfContext,
    _Outptr_result_maybenull_ PVOID* ConnectionPortCookie
);

VOID FgDisconnectNotify(_In_opt_ PVOID ConnectionCookie);

NTSTATUS FgMessageNotify(
    _In_opt_ PVOID PortCookie,
    _In_reads_bytes_opt_(InputBufferLength) PVOID InputBuffer,
    _In_ ULONG InputBufferLength,
    _Out_writes_bytes_to_opt_(OutputBufferLength, *ReturnOutputBufferLength) PVOID OutputBuffer,
    _In_ ULONG OutputBufferLength,
    _Out_ PULONG ReturnOutputBufferLength
);

FLT_PREOP_CALLBACK_STATUS FgPreCreate(
    _Inout_ PFLT_CALLBACK_DATA Data,
    _In_ PCFLT_RELATED_OBJECTS FltObjects,
    _Flt_CompletionContext_Outptr_ PVOID* CompletionContext
);

FLT_POSTOP_CALLBACK_STATUS FgPostCreate(
    _Inout_ PFLT_CALLBACK_DATA Data,
    _In_ PCFLT_RELATED_OBJECTS FltObjects,
    _In_opt_ PVOID CompletionContext,
    _In_ FLT_POST_OPERATION_FLAGS Flags
);

FLT_POSTOP_CALLBACK_STATUS FgPostCreateSafe(
    _Inout_ PFLT_CALLBACK_DATA Data,
    _In_ PCFLT_RELATED_OBJECTS FltObjects,
    _In_opt_ PVOID CompletionContext,
    _In_ FLT_POST_OPERATION_FLAGS Flags
);

FLT_PREOP_CALLBACK_STATUS FgPreWrite(
    _Inout_ PFLT_CALLBACK_DATA Data,
    _In_ PCFLT_RELATED_OBJECTS FltObjects,
    _Flt_CompletionContext_Outptr_ PVOID* CompletionContext
);

FLT_PREOP_CALLBACK_STATUS FgPreSetInformation(
    _Inout_ PFLT_CALLBACK_DATA Data,
    _In_ PCFLT_RELATED_OBJECTS FltObjects,
    _Flt_CompletionContext_Outptr_ PVOID* CompletionContext
);

static VOID FgCopyUnicodeToBuffer(
    _Out_writes_(DestChars) PWCHAR Dest,
    _In_ SIZE_T DestChars,
    _In_opt_ PCUNICODE_STRING Src
)
{
    SIZE_T copyChars = 0;
    if (DestChars == 0) {
        return;
    }
    Dest[0] = L'\0';
    if (Src == NULL || Src->Buffer == NULL || Src->Length == 0) {
        return;
    }
    copyChars = Src->Length / sizeof(WCHAR);
    if (copyChars >= DestChars) {
        copyChars = DestChars - 1;
    }
    RtlCopyMemory(Dest, Src->Buffer, copyChars * sizeof(WCHAR));
    Dest[copyChars] = L'\0';
}

static USHORT FgMeasureAndTrimPath(_Inout_updates_(FG_MAX_PATH) PWCHAR Path)
{
    SIZE_T len = 0;
    Path[FG_MAX_PATH - 1] = L'\0';
    while (len < (FG_MAX_PATH - 1) && Path[len] != L'\0') {
        len++;
    }
    while (len > 1 && Path[len - 1] == L'\\') {
        len--;
        Path[len] = L'\0';
    }
    return (USHORT)len;
}

static BOOLEAN FgContainsRecycleBin(_In_ PCUNICODE_STRING Path)
{
    static CONST WCHAR pattern[] = L"\\$RECYCLE.BIN\\";
    CONST USHORT patternChars = (sizeof(pattern) / sizeof(WCHAR)) - 1;
    USHORT pathChars;
    USHORT i;

    if (Path == NULL || Path->Buffer == NULL) {
        return FALSE;
    }

    pathChars = Path->Length / sizeof(WCHAR);
    if (pathChars < patternChars) {
        return FALSE;
    }

    for (i = 0; i <= pathChars - patternChars; i++) {
        USHORT j;
        BOOLEAN match = TRUE;
        for (j = 0; j < patternChars; j++) {
            WCHAR c = Path->Buffer[i + j];
            if (c >= L'a' && c <= L'z') {
                c = (WCHAR)(c - L'a' + L'A');
            }
            if (c != pattern[j]) {
                match = FALSE;
                break;
            }
        }
        if (match) {
            return TRUE;
        }
    }
    return FALSE;
}

static BOOLEAN FgIsPathWatched(_In_ PCUNICODE_STRING FilePath)
{
    BOOLEAN matched = FALSE;
    ULONG i;

    if (FilePath == NULL || FilePath->Buffer == NULL || FilePath->Length == 0) {
        return FALSE;
    }

    FltAcquireResourceShared(&g_Globals.WatchLock);

    for (i = 0; i < FG_MAX_WATCH_FOLDERS; i++) {
        UNICODE_STRING watchStr;
        USHORT watchBytes;

        if (!g_Globals.WatchList[i].Active || g_Globals.WatchList[i].LengthChars == 0) {
            continue;
        }

        watchBytes = (USHORT)(g_Globals.WatchList[i].LengthChars * sizeof(WCHAR));
        watchStr.Buffer = g_Globals.WatchList[i].Path;
        watchStr.Length = watchBytes;
        watchStr.MaximumLength = watchBytes;

        if (FilePath->Length < watchStr.Length) {
            continue;
        }

        if (!RtlPrefixUnicodeString(&watchStr, FilePath, TRUE)) {
            continue;
        }

        if (FilePath->Length == watchStr.Length) {
            matched = TRUE;
            break;
        }

        if (FilePath->Buffer[g_Globals.WatchList[i].LengthChars] != L'\\') {
            continue;
        }

        if (g_Globals.WatchList[i].IncludeSubfolders) {
            matched = TRUE;
            break;
        }
        else {
            USHORT totalChars = FilePath->Length / sizeof(WCHAR);
            USHORT idx;
            BOOLEAN hasSubSlash = FALSE;
            for (idx = (USHORT)(g_Globals.WatchList[i].LengthChars + 1); idx < totalChars; idx++) {
                if (FilePath->Buffer[idx] == L'\\') {
                    hasSubSlash = TRUE;
                    break;
                }
            }
            if (!hasSubSlash) {
                matched = TRUE;
                break;
            }
        }
    }

    FltReleaseResource(&g_Globals.WatchLock);
    return matched;
}

static VOID FgSendEvent(
    _In_ PFLT_CALLBACK_DATA Data,
    _In_ FG_EVENT_TYPE EventType,
    _In_ BOOLEAN IsDirectory,
    _In_ ULONG ExtraFlags,
    _In_ PCUNICODE_STRING Path,
    _In_opt_ PCUNICODE_STRING NewPath
)
{
    PFG_EVENT_RECORD rec;
    LARGE_INTEGER timeout;
    NTSTATUS status;

    if (ReadPointerNoFence((PVOID volatile*)&g_Globals.ClientPort) == NULL) {
        return;
    }

    rec = (PFG_EVENT_RECORD)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        sizeof(FG_EVENT_RECORD),
        FG_POOL_TAG
    );
    if (rec == NULL) {
        InterlockedIncrement64(&g_Globals.EventsDropped);
        return;
    }

    KeQuerySystemTimePrecise((PLARGE_INTEGER)&rec->TimestampFileTime);
    rec->EventType = (ULONG)EventType;
    rec->ProcessId = FltGetRequestorProcessId(Data);
    rec->IsDirectory = IsDirectory ? 1UL : 0UL;
    rec->ExtraFlags = ExtraFlags;

    FgCopyUnicodeToBuffer(rec->Path, FG_MAX_PATH, Path);
    FgCopyUnicodeToBuffer(rec->NewPath, FG_MAX_PATH, NewPath);

    timeout.QuadPart = -100000LL; // 10 ms

    status = FltSendMessage(
        g_Globals.FilterHandle,
        &g_Globals.ClientPort,
        rec,
        sizeof(FG_EVENT_RECORD),
        NULL,
        NULL,
        &timeout
    );

    if (NT_SUCCESS(status)) {
        InterlockedIncrement64(&g_Globals.EventsSent);
    }
    else {
        InterlockedIncrement64(&g_Globals.EventsDropped);
    }

    ExFreePoolWithTag(rec, FG_POOL_TAG);
}

static NTSTATUS FgAddOrUpdateFolder(_In_ PCWCHAR NtPath, _In_ BOOLEAN IncludeSubfolders)
{
    WCHAR clean[FG_MAX_PATH];
    USHORT lenChars;
    UNICODE_STRING newStr;
    ULONG i;
    LONG freeIdx = -1;

    RtlCopyMemory(clean, NtPath, sizeof(clean));
    lenChars = FgMeasureAndTrimPath(clean);
    if (lenChars == 0) {
        return STATUS_INVALID_PARAMETER;
    }

    newStr.Buffer = clean;
    newStr.Length = (USHORT)(lenChars * sizeof(WCHAR));
    newStr.MaximumLength = sizeof(clean);

    FltAcquireResourceExclusive(&g_Globals.WatchLock);

    for (i = 0; i < FG_MAX_WATCH_FOLDERS; i++) {
        if (g_Globals.WatchList[i].Active) {
            UNICODE_STRING curStr;
            curStr.Buffer = g_Globals.WatchList[i].Path;
            curStr.Length = (USHORT)(g_Globals.WatchList[i].LengthChars * sizeof(WCHAR));
            curStr.MaximumLength = sizeof(g_Globals.WatchList[i].Path);

            if (RtlEqualUnicodeString(&curStr, &newStr, TRUE)) {
                g_Globals.WatchList[i].IncludeSubfolders = IncludeSubfolders;
                FltReleaseResource(&g_Globals.WatchLock);
                return STATUS_SUCCESS;
            }
        }
        else if (freeIdx < 0) {
            freeIdx = (LONG)i;
        }
    }

    if (freeIdx < 0) {
        FltReleaseResource(&g_Globals.WatchLock);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlCopyMemory(g_Globals.WatchList[freeIdx].Path, clean, sizeof(clean));
    g_Globals.WatchList[freeIdx].LengthChars = lenChars;
    g_Globals.WatchList[freeIdx].IncludeSubfolders = IncludeSubfolders;
    g_Globals.WatchList[freeIdx].Active = TRUE;
    g_Globals.WatchCount++;

    FltReleaseResource(&g_Globals.WatchLock);
    return STATUS_SUCCESS;
}

static NTSTATUS FgRemoveFolder(_In_ PCWCHAR NtPath)
{
    WCHAR clean[FG_MAX_PATH];
    USHORT lenChars;
    UNICODE_STRING targetStr;
    ULONG i;
    NTSTATUS status = STATUS_NOT_FOUND;

    RtlCopyMemory(clean, NtPath, sizeof(clean));
    lenChars = FgMeasureAndTrimPath(clean);
    if (lenChars == 0) {
        return STATUS_INVALID_PARAMETER;
    }

    targetStr.Buffer = clean;
    targetStr.Length = (USHORT)(lenChars * sizeof(WCHAR));
    targetStr.MaximumLength = sizeof(clean);

    FltAcquireResourceExclusive(&g_Globals.WatchLock);

    for (i = 0; i < FG_MAX_WATCH_FOLDERS; i++) {
        if (g_Globals.WatchList[i].Active) {
            UNICODE_STRING curStr;
            curStr.Buffer = g_Globals.WatchList[i].Path;
            curStr.Length = (USHORT)(g_Globals.WatchList[i].LengthChars * sizeof(WCHAR));
            curStr.MaximumLength = sizeof(g_Globals.WatchList[i].Path);

            if (RtlEqualUnicodeString(&curStr, &targetStr, TRUE)) {
                RtlZeroMemory(&g_Globals.WatchList[i], sizeof(FG_WATCH_ENTRY));
                if (g_Globals.WatchCount > 0) {
                    g_Globals.WatchCount--;
                }
                status = STATUS_SUCCESS;
                break;
            }
        }
    }

    FltReleaseResource(&g_Globals.WatchLock);
    return status;
}

static VOID FgClearFolders(VOID)
{
    FltAcquireResourceExclusive(&g_Globals.WatchLock);
    RtlZeroMemory(g_Globals.WatchList, sizeof(g_Globals.WatchList));
    g_Globals.WatchCount = 0;
    FltReleaseResource(&g_Globals.WatchLock);
}

NTSTATUS FgInstanceSetup(
    _In_ PCFLT_RELATED_OBJECTS FltObjects,
    _In_ FLT_INSTANCE_SETUP_FLAGS Flags,
    _In_ DEVICE_TYPE VolumeDeviceType,
    _In_ FLT_FILESYSTEM_TYPE VolumeFilesystemType
)
{
    UNREFERENCED_PARAMETER(FltObjects);
    UNREFERENCED_PARAMETER(Flags);
    UNREFERENCED_PARAMETER(VolumeDeviceType);
    UNREFERENCED_PARAMETER(VolumeFilesystemType);
    return STATUS_SUCCESS;
}

NTSTATUS FgConnectNotify(
    _In_ PFLT_PORT ClientPort,
    _In_opt_ PVOID ServerPortCookie,
    _In_reads_bytes_opt_(SizeOfContext) PVOID ConnectionContext,
    _In_ ULONG SizeOfContext,
    _Outptr_result_maybenull_ PVOID* ConnectionPortCookie
)
{
    UNREFERENCED_PARAMETER(ServerPortCookie);
    UNREFERENCED_PARAMETER(ConnectionContext);
    UNREFERENCED_PARAMETER(SizeOfContext);

    *ConnectionPortCookie = NULL;

    if (ReadPointerNoFence((PVOID volatile*)&g_Globals.ClientPort) != NULL) {
        return STATUS_CONNECTION_ACTIVE;
    }

    g_Globals.ClientPort = ClientPort;
    KdPrint(("[FolderGuard] User-mode client connected.\n"));
    return STATUS_SUCCESS;
}

VOID FgDisconnectNotify(_In_opt_ PVOID ConnectionCookie)
{
    UNREFERENCED_PARAMETER(ConnectionCookie);

    FltCloseClientPort(g_Globals.FilterHandle, &g_Globals.ClientPort);
    KdPrint(("[FolderGuard] User-mode client disconnected.\n"));
}

NTSTATUS FgMessageNotify(
    _In_opt_ PVOID PortCookie,
    _In_reads_bytes_opt_(InputBufferLength) PVOID InputBuffer,
    _In_ ULONG InputBufferLength,
    _Out_writes_bytes_to_opt_(OutputBufferLength, *ReturnOutputBufferLength) PVOID OutputBuffer,
    _In_ ULONG OutputBufferLength,
    _Out_ PULONG ReturnOutputBufferLength
)
{
    FG_COMMAND_MSG cmd;
    NTSTATUS status = STATUS_SUCCESS;

    UNREFERENCED_PARAMETER(PortCookie);

    *ReturnOutputBufferLength = 0;

    if (InputBuffer == NULL || InputBufferLength < sizeof(FG_COMMAND_MSG)) {
        return STATUS_INVALID_PARAMETER;
    }

    __try {
        RtlCopyMemory(&cmd, InputBuffer, sizeof(FG_COMMAND_MSG));
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        return GetExceptionCode();
    }

    cmd.NtPath[FG_MAX_PATH - 1] = L'\0';

    switch (cmd.Command) {
    case FgCmdAddFolder:
        status = FgAddOrUpdateFolder(cmd.NtPath, cmd.Flags != 0);
        break;

    case FgCmdRemoveFolder:
        status = FgRemoveFolder(cmd.NtPath);
        break;

    case FgCmdClearFolders:
        FgClearFolders();
        status = STATUS_SUCCESS;
        break;

    case FgCmdSetPaused:
        InterlockedExchange(&g_Globals.IsPaused, cmd.Flags != 0 ? 1L : 0L);
        status = STATUS_SUCCESS;
        break;

    case FgCmdGetStats:
        if (OutputBuffer == NULL || OutputBufferLength < sizeof(FG_STATS_REPLY)) {
            status = STATUS_BUFFER_TOO_SMALL;
        }
        else {
            FG_STATS_REPLY stats;
            FltAcquireResourceShared(&g_Globals.WatchLock);
            stats.ActiveFolderCount = g_Globals.WatchCount;
            FltReleaseResource(&g_Globals.WatchLock);

            stats.IsPaused = (InterlockedCompareExchange(&g_Globals.IsPaused, 0, 0) != 0) ? 1UL : 0UL;
            stats.TotalEventsSent = InterlockedCompareExchange64(&g_Globals.EventsSent, 0, 0);
            stats.TotalEventsDropped = InterlockedCompareExchange64(&g_Globals.EventsDropped, 0, 0);

            __try {
                RtlCopyMemory(OutputBuffer, &stats, sizeof(FG_STATS_REPLY));
                *ReturnOutputBufferLength = sizeof(FG_STATS_REPLY);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                status = GetExceptionCode();
            }
        }
        break;

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    return status;
}

FLT_PREOP_CALLBACK_STATUS FgPreCreate(
    _Inout_ PFLT_CALLBACK_DATA Data,
    _In_ PCFLT_RELATED_OBJECTS FltObjects,
    _Flt_CompletionContext_Outptr_ PVOID* CompletionContext
)
{
    UNREFERENCED_PARAMETER(FltObjects);

    *CompletionContext = NULL;

    if (ReadPointerNoFence((PVOID volatile*)&g_Globals.ClientPort) == NULL) {
        return FLT_PREOP_SUCCESS_NO_CALLBACK;
    }
    if (InterlockedCompareExchange(&g_Globals.IsPaused, 0, 0) != 0) {
        return FLT_PREOP_SUCCESS_NO_CALLBACK;
    }
    if (Data->Iopb->TargetFileObject == NULL) {
        return FLT_PREOP_SUCCESS_NO_CALLBACK;
    }

    return FLT_PREOP_SUCCESS_WITH_CALLBACK;
}

static VOID FgProcessPostCreate(
    _Inout_ PFLT_CALLBACK_DATA Data,
    _In_ PCFLT_RELATED_OBJECTS FltObjects
)
{
    ULONG_PTR info = Data->IoStatus.Information;
    ULONG createOptions = Data->Iopb->Parameters.Create.Options;
    FG_EVENT_TYPE evType;
    ULONG extraFlags = FG_FLAG_NONE;
    PFLT_FILE_NAME_INFORMATION nameInfo = NULL;
    BOOLEAN isDir = FALSE;
    NTSTATUS status;

    if (info == FILE_CREATED) {
        evType = FgEventCreated;
    }
    else if (info == FILE_OVERWRITTEN || info == FILE_SUPERSEDED) {
        evType = FgEventModified;
        extraFlags = FG_FLAG_OVERWRITTEN;
    }
    else if (FlagOn(createOptions, FILE_DELETE_ON_CLOSE)) {
        evType = FgEventDeleted;
        extraFlags = FG_FLAG_DELETE_ON_CLOSE;
    }
    else {
        return;
    }

    status = FltGetFileNameInformation(
        Data,
        FLT_FILE_NAME_NORMALIZED | FLT_FILE_NAME_QUERY_DEFAULT,
        &nameInfo
    );
    if (!NT_SUCCESS(status) || nameInfo == NULL) {
        return;
    }

    if (FgIsPathWatched(&nameInfo->Name)) {
        if (!NT_SUCCESS(FltIsDirectory(FltObjects->FileObject, FltObjects->Instance, &isDir))) {
            isDir = BooleanFlagOn(createOptions, FILE_DIRECTORY_FILE);
        }
        FgSendEvent(Data, evType, isDir, extraFlags, &nameInfo->Name, NULL);
    }

    FltReleaseFileNameInformation(nameInfo);
}

FLT_POSTOP_CALLBACK_STATUS FgPostCreateSafe(
    _Inout_ PFLT_CALLBACK_DATA Data,
    _In_ PCFLT_RELATED_OBJECTS FltObjects,
    _In_opt_ PVOID CompletionContext,
    _In_ FLT_POST_OPERATION_FLAGS Flags
)
{
    UNREFERENCED_PARAMETER(CompletionContext);
    UNREFERENCED_PARAMETER(Flags);

    FgProcessPostCreate(Data, FltObjects);
    return FLT_POSTOP_FINISHED_PROCESSING;
}

FLT_POSTOP_CALLBACK_STATUS FgPostCreate(
    _Inout_ PFLT_CALLBACK_DATA Data,
    _In_ PCFLT_RELATED_OBJECTS FltObjects,
    _In_opt_ PVOID CompletionContext,
    _In_ FLT_POST_OPERATION_FLAGS Flags
)
{
    FLT_POSTOP_CALLBACK_STATUS retStatus = FLT_POSTOP_FINISHED_PROCESSING;

    UNREFERENCED_PARAMETER(CompletionContext);

    if (FlagOn(Flags, FLTFL_POST_OPERATION_DRAINING)) {
        return FLT_POSTOP_FINISHED_PROCESSING;
    }
    if (!NT_SUCCESS(Data->IoStatus.Status) || Data->IoStatus.Status == STATUS_REPARSE) {
        return FLT_POSTOP_FINISHED_PROCESSING;
    }

    if (KeGetCurrentIrql() > APC_LEVEL) {
        if (FltDoCompletionProcessingWhenSafe(Data, FltObjects, NULL, Flags, FgPostCreateSafe, &retStatus)) {
            return retStatus;
        }
        return FLT_POSTOP_FINISHED_PROCESSING;
    }

    FgProcessPostCreate(Data, FltObjects);
    return FLT_POSTOP_FINISHED_PROCESSING;
}

FLT_PREOP_CALLBACK_STATUS FgPreWrite(
    _Inout_ PFLT_CALLBACK_DATA Data,
    _In_ PCFLT_RELATED_OBJECTS FltObjects,
    _Flt_CompletionContext_Outptr_ PVOID* CompletionContext
)
{
    PFLT_FILE_NAME_INFORMATION nameInfo = NULL;
    BOOLEAN isDir = FALSE;
    NTSTATUS status;

    *CompletionContext = NULL;

    if (ReadPointerNoFence((PVOID volatile*)&g_Globals.ClientPort) == NULL) {
        return FLT_PREOP_SUCCESS_NO_CALLBACK;
    }
    if (InterlockedCompareExchange(&g_Globals.IsPaused, 0, 0) != 0) {
        return FLT_PREOP_SUCCESS_NO_CALLBACK;
    }
    if (KeGetCurrentIrql() > APC_LEVEL) {
        return FLT_PREOP_SUCCESS_NO_CALLBACK;
    }
    if (FlagOn(Data->Iopb->IrpFlags, IRP_PAGING_IO | IRP_SYNCHRONOUS_PAGING_IO)) {
        return FLT_PREOP_SUCCESS_NO_CALLBACK;
    }
    if (Data->Iopb->TargetFileObject == NULL || Data->Iopb->Parameters.Write.Length == 0) {
        return FLT_PREOP_SUCCESS_NO_CALLBACK;
    }

    status = FltGetFileNameInformation(
        Data,
        FLT_FILE_NAME_NORMALIZED | FLT_FILE_NAME_QUERY_DEFAULT,
        &nameInfo
    );
    if (!NT_SUCCESS(status) || nameInfo == NULL) {
        return FLT_PREOP_SUCCESS_NO_CALLBACK;
    }

    if (FgIsPathWatched(&nameInfo->Name)) {
        (void)FltIsDirectory(FltObjects->FileObject, FltObjects->Instance, &isDir);
        FgSendEvent(Data, FgEventModified, isDir, FG_FLAG_NONE, &nameInfo->Name, NULL);
    }

    FltReleaseFileNameInformation(nameInfo);
    return FLT_PREOP_SUCCESS_NO_CALLBACK;
}

FLT_PREOP_CALLBACK_STATUS FgPreSetInformation(
    _Inout_ PFLT_CALLBACK_DATA Data,
    _In_ PCFLT_RELATED_OBJECTS FltObjects,
    _Flt_CompletionContext_Outptr_ PVOID* CompletionContext
)
{
    FILE_INFORMATION_CLASS infoClass;
    PVOID infoBuf;
    ULONG infoLen;
    PFLT_FILE_NAME_INFORMATION srcInfo = NULL;
    BOOLEAN isDir = FALSE;
    NTSTATUS status;

    *CompletionContext = NULL;

    if (ReadPointerNoFence((PVOID volatile*)&g_Globals.ClientPort) == NULL) {
        return FLT_PREOP_SUCCESS_NO_CALLBACK;
    }
    if (InterlockedCompareExchange(&g_Globals.IsPaused, 0, 0) != 0) {
        return FLT_PREOP_SUCCESS_NO_CALLBACK;
    }
    if (KeGetCurrentIrql() > APC_LEVEL) {
        return FLT_PREOP_SUCCESS_NO_CALLBACK;
    }
    if (Data->Iopb->TargetFileObject == NULL) {
        return FLT_PREOP_SUCCESS_NO_CALLBACK;
    }

    infoClass = Data->Iopb->Parameters.SetFileInformation.FileInformationClass;
    infoBuf = Data->Iopb->Parameters.SetFileInformation.InfoBuffer;
    infoLen = Data->Iopb->Parameters.SetFileInformation.Length;

    if (infoBuf == NULL) {
        return FLT_PREOP_SUCCESS_NO_CALLBACK;
    }

    if (infoClass == FileDispositionInformation) {
        PFILE_DISPOSITION_INFORMATION disp = (PFILE_DISPOSITION_INFORMATION)infoBuf;
        if (infoLen < sizeof(FILE_DISPOSITION_INFORMATION) || !disp->DeleteFile) {
            return FLT_PREOP_SUCCESS_NO_CALLBACK;
        }

        status = FltGetFileNameInformation(Data, FLT_FILE_NAME_NORMALIZED | FLT_FILE_NAME_QUERY_DEFAULT, &srcInfo);
        if (NT_SUCCESS(status) && srcInfo != NULL) {
            if (FgIsPathWatched(&srcInfo->Name)) {
                (void)FltIsDirectory(FltObjects->FileObject, FltObjects->Instance, &isDir);
                FgSendEvent(Data, FgEventDeleted, isDir, FG_FLAG_NONE, &srcInfo->Name, NULL);
            }
            FltReleaseFileNameInformation(srcInfo);
        }
        return FLT_PREOP_SUCCESS_NO_CALLBACK;
    }

    if (infoClass == FileDispositionInformationEx) {
        PFILE_DISPOSITION_INFORMATION_EX dispEx = (PFILE_DISPOSITION_INFORMATION_EX)infoBuf;
        if (infoLen < sizeof(FILE_DISPOSITION_INFORMATION_EX) || !FlagOn(dispEx->Flags, FILE_DISPOSITION_DELETE)) {
            return FLT_PREOP_SUCCESS_NO_CALLBACK;
        }

        status = FltGetFileNameInformation(Data, FLT_FILE_NAME_NORMALIZED | FLT_FILE_NAME_QUERY_DEFAULT, &srcInfo);
        if (NT_SUCCESS(status) && srcInfo != NULL) {
            if (FgIsPathWatched(&srcInfo->Name)) {
                (void)FltIsDirectory(FltObjects->FileObject, FltObjects->Instance, &isDir);
                FgSendEvent(Data, FgEventDeleted, isDir, FG_FLAG_NONE, &srcInfo->Name, NULL);
            }
            FltReleaseFileNameInformation(srcInfo);
        }
        return FLT_PREOP_SUCCESS_NO_CALLBACK;
    }

    if (infoClass == FileRenameInformation || infoClass == FileRenameInformationEx) {
        PFILE_RENAME_INFORMATION ren = (PFILE_RENAME_INFORMATION)infoBuf;
        PFLT_FILE_NAME_INFORMATION destInfo = NULL;
        BOOLEAN srcWatched = FALSE;
        BOOLEAN destWatched = FALSE;

        if (infoLen < sizeof(FILE_RENAME_INFORMATION)) {
            return FLT_PREOP_SUCCESS_NO_CALLBACK;
        }

        status = FltGetFileNameInformation(Data, FLT_FILE_NAME_NORMALIZED | FLT_FILE_NAME_QUERY_DEFAULT, &srcInfo);
        if (!NT_SUCCESS(status) || srcInfo == NULL) {
            return FLT_PREOP_SUCCESS_NO_CALLBACK;
        }

        status = FltGetDestinationFileNameInformation(
            FltObjects->Instance,
            FltObjects->FileObject,
            ren->RootDirectory,
            ren->FileName,
            ren->FileNameLength,
            FLT_FILE_NAME_NORMALIZED | FLT_FILE_NAME_QUERY_DEFAULT,
            &destInfo
        );

        srcWatched = FgIsPathWatched(&srcInfo->Name);
        if (NT_SUCCESS(status) && destInfo != NULL) {
            destWatched = FgIsPathWatched(&destInfo->Name);
        }

        if (srcWatched || destWatched) {
            (void)FltIsDirectory(FltObjects->FileObject, FltObjects->Instance, &isDir);

            if (srcWatched && destWatched) {
                FgSendEvent(Data, FgEventRenamed, isDir, FG_FLAG_NONE, &srcInfo->Name, &destInfo->Name);
            }
            else if (!srcWatched && destWatched) {
                FgSendEvent(Data, FgEventCreated, isDir, FG_FLAG_MOVED_IN, &destInfo->Name, &srcInfo->Name);
            }
            else if (srcWatched && destInfo != NULL) {
                if (FgContainsRecycleBin(&destInfo->Name)) {
                    FgSendEvent(Data, FgEventDeleted, isDir, FG_FLAG_RECYCLE_BIN, &srcInfo->Name, &destInfo->Name);
                }
                else {
                    FgSendEvent(Data, FgEventRenamed, isDir, FG_FLAG_MOVED_OUT, &srcInfo->Name, &destInfo->Name);
                }
            }
            else if (srcWatched) {
                FgSendEvent(Data, FgEventRenamed, isDir, FG_FLAG_MOVED_OUT, &srcInfo->Name, NULL);
            }
        }

        if (destInfo != NULL) {
            FltReleaseFileNameInformation(destInfo);
        }
        FltReleaseFileNameInformation(srcInfo);
        return FLT_PREOP_SUCCESS_NO_CALLBACK;
    }

    return FLT_PREOP_SUCCESS_NO_CALLBACK;
}

CONST FLT_OPERATION_REGISTRATION Callbacks[] = {
    { IRP_MJ_CREATE,          0, FgPreCreate,         FgPostCreate },
    { IRP_MJ_WRITE,           0, FgPreWrite,          NULL },
    { IRP_MJ_SET_INFORMATION, 0, FgPreSetInformation, NULL },
    { IRP_MJ_OPERATION_END }
};

CONST FLT_REGISTRATION FilterRegistration = {
    sizeof(FLT_REGISTRATION),
    FLT_REGISTRATION_VERSION,
    0,
    NULL,
    Callbacks,
    FgFilterUnload,
    FgInstanceSetup,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL
};

NTSTATUS FgFilterUnload(_In_ FLT_FILTER_UNLOAD_FLAGS Flags)
{
    UNREFERENCED_PARAMETER(Flags);

    KdPrint(("[FolderGuard] Unloading driver...\n"));

    if (g_Globals.ServerPort != NULL) {
        FltCloseCommunicationPort(g_Globals.ServerPort);
        g_Globals.ServerPort = NULL;
    }

    if (g_Globals.FilterHandle != NULL) {
        FltUnregisterFilter(g_Globals.FilterHandle);
        g_Globals.FilterHandle = NULL;
    }

    ExDeleteResourceLite(&g_Globals.WatchLock);
    KdPrint(("[FolderGuard] Driver unloaded cleanly.\n"));
    return STATUS_SUCCESS;
}

NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    NTSTATUS status;
    PSECURITY_DESCRIPTOR sd = NULL;
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING portName;

    UNREFERENCED_PARAMETER(RegistryPath);

    RtlZeroMemory(&g_Globals, sizeof(g_Globals));

    status = ExInitializeResourceLite(&g_Globals.WatchLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = FltRegisterFilter(DriverObject, &FilterRegistration, &g_Globals.FilterHandle);
    if (!NT_SUCCESS(status)) {
        ExDeleteResourceLite(&g_Globals.WatchLock);
        return status;
    }

    status = FltBuildDefaultSecurityDescriptor(&sd, FLT_PORT_ALL_ACCESS);
    if (!NT_SUCCESS(status)) {
        FltUnregisterFilter(g_Globals.FilterHandle);
        ExDeleteResourceLite(&g_Globals.WatchLock);
        return status;
    }

    RtlInitUnicodeString(&portName, FG_PORT_NAME);
    InitializeObjectAttributes(&oa, &portName, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, sd);

    status = FltCreateCommunicationPort(
        g_Globals.FilterHandle,
        &g_Globals.ServerPort,
        &oa,
        NULL,
        FgConnectNotify,
        FgDisconnectNotify,
        FgMessageNotify,
        1
    );

    FltFreeSecurityDescriptor(sd);

    if (!NT_SUCCESS(status)) {
        FltUnregisterFilter(g_Globals.FilterHandle);
        ExDeleteResourceLite(&g_Globals.WatchLock);
        return status;
    }

    status = FltStartFiltering(g_Globals.FilterHandle);
    if (!NT_SUCCESS(status)) {
        FltCloseCommunicationPort(g_Globals.ServerPort);
        FltUnregisterFilter(g_Globals.FilterHandle);
        ExDeleteResourceLite(&g_Globals.WatchLock);
        return status;
    }

    KdPrint(("[FolderGuard] Minifilter driver loaded and filtering started.\n"));
    return STATUS_SUCCESS;
}