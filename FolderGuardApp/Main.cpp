#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include "DriverController.h"
#include "ReportExporter.h"

#include "imgui.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx11.h"

#include <d3d11.h>
#include <dxgi.h>
#include <dwmapi.h>
#include <shobjidl.h>
#include <shellapi.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif

constexpr UINT WM_TRAYICON = WM_APP + 101;
constexpr UINT ID_TRAY_OPEN = 1001;
constexpr UINT ID_TRAY_PAUSE = 1002;
constexpr UINT ID_TRAY_EXIT = 1003;

// DirectX 11 globals
static ID3D11Device* g_pd3dDevice = nullptr;
static ID3D11DeviceContext* g_pd3dDeviceContext = nullptr;
static IDXGISwapChain* g_pSwapChain = nullptr;
static ID3D11RenderTargetView* g_mainRenderTargetView = nullptr;
static UINT g_ResizeWidth = 0;
static UINT g_ResizeHeight = 0;

// Window / Tray globals
static HWND g_hWnd = nullptr;
static NOTIFYICONDATAW g_trayData{};
static bool g_trayAdded = false;
static bool g_forceExit = false;
static bool g_minimizeToTraySetting = true;
static bool g_isPausedGlobal = false;

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

// ============================================================================
// DirectX 11 Helpers
// ============================================================================
static void CreateRenderTarget() {
    ID3D11Texture2D* pBackBuffer = nullptr;
    if (SUCCEEDED(g_pSwapChain->GetBuffer(0, IID_PPV_ARGS(&pBackBuffer))) && pBackBuffer) {
        g_pd3dDevice->CreateRenderTargetView(pBackBuffer, nullptr, &g_mainRenderTargetView);
        pBackBuffer->Release();
    }
}

static void CleanupRenderTarget() {
    if (g_mainRenderTargetView) {
        g_mainRenderTargetView->Release();
        g_mainRenderTargetView = nullptr;
    }
}

static bool CreateDeviceD3D(HWND hWnd) {
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 2;
    sd.BufferDesc.Width = 0;
    sd.BufferDesc.Height = 0;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hWnd;
    sd.SampleDesc.Count = 1;
    sd.SampleDesc.Quality = 0;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    UINT createDeviceFlags = 0;
    D3D_FEATURE_LEVEL featureLevel{};
    const D3D_FEATURE_LEVEL featureLevelArray[2] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0 };

    HRESULT res = D3D11CreateDeviceAndSwapChain(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        createDeviceFlags,
        featureLevelArray,
        2,
        D3D11_SDK_VERSION,
        &sd,
        &g_pSwapChain,
        &g_pd3dDevice,
        &featureLevel,
        &g_pd3dDeviceContext
    );

    if (res == DXGI_ERROR_UNSUPPORTED) {
        res = D3D11CreateDeviceAndSwapChain(
            nullptr,
            D3D_DRIVER_TYPE_WARP,
            nullptr,
            createDeviceFlags,
            featureLevelArray,
            2,
            D3D11_SDK_VERSION,
            &sd,
            &g_pSwapChain,
            &g_pd3dDevice,
            &featureLevel,
            &g_pd3dDeviceContext
        );
    }

    if (FAILED(res)) {
        return false;
    }

    CreateRenderTarget();
    return true;
}

static void CleanupDeviceD3D() {
    CleanupRenderTarget();
    if (g_pSwapChain) { g_pSwapChain->Release(); g_pSwapChain = nullptr; }
    if (g_pd3dDeviceContext) { g_pd3dDeviceContext->Release(); g_pd3dDeviceContext = nullptr; }
    if (g_pd3dDevice) { g_pd3dDevice->Release(); g_pd3dDevice = nullptr; }
}

// ============================================================================
// System Tray & Win32 Dialog Helpers
// ============================================================================
static void InitTrayIcon(HWND hwnd) {
    if (g_trayAdded) return;
    g_trayData = {};
    g_trayData.cbSize = sizeof(NOTIFYICONDATAW);
    g_trayData.hWnd = hwnd;
    g_trayData.uID = 1;
    g_trayData.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_trayData.uCallbackMessage = WM_TRAYICON;
    g_trayData.hIcon = LoadIconW(nullptr, IDI_SHIELD);
    wcscpy_s(g_trayData.szTip, L"FolderGuard - Моніторинг файлової системи");

    if (Shell_NotifyIconW(NIM_ADD, &g_trayData)) {
        g_trayAdded = true;
    }
}

static void RemoveTrayIcon() {
    if (g_trayAdded) {
        Shell_NotifyIconW(NIM_DELETE, &g_trayData);
        g_trayAdded = false;
    }
}

static void ShowTrayBalloon(const std::wstring& title, const std::wstring& text, DWORD infoFlags = NIIF_INFO) {
    if (!g_trayAdded) return;
    g_trayData.uFlags = NIF_INFO;
    g_trayData.dwInfoFlags = infoFlags;
    wcsncpy_s(g_trayData.szInfoTitle, title.c_str(), _TRUNCATE);
    wcsncpy_s(g_trayData.szInfo, text.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &g_trayData);
}

static void RestoreFromTray() {
    if (!g_hWnd) return;
    ShowWindow(g_hWnd, SW_RESTORE);
    SetForegroundWindow(g_hWnd);
}

static bool PickFolderDialog(HWND owner, std::wstring& outPath) {
    IFileOpenDialog* pDlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&pDlg))) || !pDlg) {
        return false;
    }
    DWORD options = 0;
    pDlg->GetOptions(&options);
    pDlg->SetOptions(options | FOS_PICKFOLDERS | FOS_PATHMUSTEXIST | FOS_FORCEFILESYSTEM);
    pDlg->SetTitle(L"Оберіть папку для моніторингу");

    bool ok = false;
    if (SUCCEEDED(pDlg->Show(owner))) {
        IShellItem* pItem = nullptr;
        if (SUCCEEDED(pDlg->GetResult(&pItem)) && pItem) {
            PWSTR pszPath = nullptr;
            if (SUCCEEDED(pItem->GetDisplayName(SIGDN_FILESYSPATH, &pszPath)) && pszPath) {
                outPath = pszPath;
                CoTaskMemFree(pszPath);
                ok = true;
            }
            pItem->Release();
        }
    }
    pDlg->Release();
    return ok;
}

static bool PickSysFileDialog(HWND owner, std::wstring& outPath) {
    IFileOpenDialog* pDlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&pDlg))) || !pDlg) {
        return false;
    }
    COMDLG_FILTERSPEC filters[] = {
        { L"Драйвери ядра (*.sys)", L"*.sys" },
        { L"Усі файли (*.*)", L"*.*" }
    };
    pDlg->SetFileTypes(2, filters);
    pDlg->SetTitle(L"Оберіть файл драйвера FolderGuardDriver.sys");

    bool ok = false;
    if (SUCCEEDED(pDlg->Show(owner))) {
        IShellItem* pItem = nullptr;
        if (SUCCEEDED(pDlg->GetResult(&pItem)) && pItem) {
            PWSTR pszPath = nullptr;
            if (SUCCEEDED(pItem->GetDisplayName(SIGDN_FILESYSPATH, &pszPath)) && pszPath) {
                outPath = pszPath;
                CoTaskMemFree(pszPath);
                ok = true;
            }
            pItem->Release();
        }
    }
    pDlg->Release();
    return ok;
}

static bool SaveFileDialog(HWND owner, const wchar_t* title, const wchar_t* filterName, const wchar_t* filterExt, const wchar_t* defaultExt, const wchar_t* defaultName, std::wstring& outPath) {
    IFileSaveDialog* pDlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&pDlg))) || !pDlg) {
        return false;
    }
    COMDLG_FILTERSPEC filters[] = {
        { filterName, filterExt },
        { L"Усі файли (*.*)", L"*.*" }
    };
    pDlg->SetFileTypes(2, filters);
    pDlg->SetDefaultExtension(defaultExt);
    pDlg->SetFileName(defaultName);
    pDlg->SetTitle(title);

    bool ok = false;
    if (SUCCEEDED(pDlg->Show(owner))) {
        IShellItem* pItem = nullptr;
        if (SUCCEEDED(pDlg->GetResult(&pItem)) && pItem) {
            PWSTR pszPath = nullptr;
            if (SUCCEEDED(pItem->GetDisplayName(SIGDN_FILESYSPATH, &pszPath)) && pszPath) {
                outPath = pszPath;
                CoTaskMemFree(pszPath);
                ok = true;
            }
            pItem->Release();
        }
    }
    pDlg->Release();
    return ok;
}

static void CopyTextToClipboard(HWND hwnd, const std::string& utf8) {
    std::wstring w = DriverController::Utf8ToWide(utf8);
    if (!OpenClipboard(hwnd)) return;
    EmptyClipboard();
    size_t bytes = (w.size() + 1) * sizeof(wchar_t);
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (hMem) {
        void* pMem = GlobalLock(hMem);
        if (pMem) {
            memcpy(pMem, w.c_str(), bytes);
            GlobalUnlock(hMem);
            SetClipboardData(CF_UNICODETEXT, hMem);
        }
        else {
            GlobalFree(hMem);
        }
    }
    CloseClipboard();
}

static void OpenInExplorer(const std::string& utf8Path) {
    std::wstring wPath = DriverController::Utf8ToWide(utf8Path);
    std::error_code ec;
    if (std::filesystem::exists(wPath, ec)) {
        if (std::filesystem::is_directory(wPath, ec)) {
            ShellExecuteW(nullptr, L"open", wPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            return;
        }
        std::wstring param = L"/select,\"" + wPath + L"\"";
        ShellExecuteW(nullptr, L"open", L"explorer.exe", param.c_str(), nullptr, SW_SHOWNORMAL);
        return;
    }
    std::filesystem::path p(wPath);
    if (p.has_parent_path() && std::filesystem::exists(p.parent_path(), ec)) {
        ShellExecuteW(nullptr, L"open", p.parent_path().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
}

// ============================================================================
// String / Theme / Config Helpers
// ============================================================================
static std::wstring ToLowerWide(const std::string& utf8) {
    std::wstring w = DriverController::Utf8ToWide(utf8);
    if (!w.empty()) {
        CharLowerBuffW(w.data(), static_cast<DWORD>(w.size()));
    }
    return w;
}

static bool ContainsCaseInsensitive(const std::string& haystackUtf8, const std::wstring& needleLowerW) {
    if (needleLowerW.empty()) return true;
    std::wstring h = ToLowerWide(haystackUtf8);
    return h.find(needleLowerW) != std::wstring::npos;
}

static const char* EventTypeLabelUa(FG_EVENT_TYPE type) {
    switch (type) {
    case FgEventCreated:  return "Створено";
    case FgEventModified: return "Змінено";
    case FgEventDeleted:  return "Видалено";
    case FgEventRenamed:  return "Перейменовано";
    default:              return "Інше";
    }
}

static ImVec4 EventTypeColor(FG_EVENT_TYPE type, bool darkTheme) {
    if (darkTheme) {
        switch (type) {
        case FgEventCreated:  return ImVec4(0.26f, 0.82f, 0.48f, 1.0f);
        case FgEventModified: return ImVec4(0.32f, 0.68f, 0.98f, 1.0f);
        case FgEventDeleted:  return ImVec4(0.95f, 0.36f, 0.36f, 1.0f);
        case FgEventRenamed:  return ImVec4(0.96f, 0.74f, 0.25f, 1.0f);
        default:              return ImVec4(0.75f, 0.75f, 0.75f, 1.0f);
        }
    }
    else {
        switch (type) {
        case FgEventCreated:  return ImVec4(0.08f, 0.56f, 0.25f, 1.0f);
        case FgEventModified: return ImVec4(0.10f, 0.42f, 0.80f, 1.0f);
        case FgEventDeleted:  return ImVec4(0.78f, 0.16f, 0.16f, 1.0f);
        case FgEventRenamed:  return ImVec4(0.75f, 0.48f, 0.04f, 1.0f);
        default:              return ImVec4(0.35f, 0.35f, 0.35f, 1.0f);
        }
    }
}

static std::string FormatExtraFlags(uint32_t flags) {
    if (flags == FG_FLAG_NONE) return "";
    std::string out;
    auto append = [&](const char* tag) {
        if (!out.empty()) out += " ";
        out += tag;
        };
    if (flags & FG_FLAG_RECYCLE_BIN)     append("[Кошик]");
    if (flags & FG_FLAG_MOVED_IN)        append("[Переміщено В]");
    if (flags & FG_FLAG_MOVED_OUT)       append("[Переміщено З]");
    if (flags & FG_FLAG_OVERWRITTEN)     append("[Перезапис]");
    if (flags & FG_FLAG_DELETE_ON_CLOSE) append("[DeleteOnClose]");
    return out;
}

static void ApplyAppStyle(bool darkTheme, float dpiScale) {
    if (darkTheme) {
        ImGui::StyleColorsDark();
    }
    else {
        ImGui::StyleColorsLight();
    }

    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 8.0f;
    style.ChildRounding = 6.0f;
    style.FrameRounding = 5.0f;
    style.PopupRounding = 6.0f;
    style.ScrollbarRounding = 6.0f;
    style.GrabRounding = 4.0f;
    style.TabRounding = 6.0f;

    style.WindowPadding = ImVec2(12.0f, 10.0f);
    style.FramePadding = ImVec2(8.0f, 5.0f);
    style.ItemSpacing = ImVec2(8.0f, 6.0f);
    style.CellPadding = ImVec2(6.0f, 4.0f);
    style.WindowBorderSize = 1.0f;
    style.ChildBorderSize = 1.0f;

    if (darkTheme) {
        ImVec4* c = style.Colors;
        c[ImGuiCol_WindowBg] = ImVec4(0.09f, 0.10f, 0.12f, 1.00f);
        c[ImGuiCol_ChildBg] = ImVec4(0.12f, 0.13f, 0.16f, 1.00f);
        c[ImGuiCol_PopupBg] = ImVec4(0.13f, 0.14f, 0.17f, 0.98f);
        c[ImGuiCol_Border] = ImVec4(0.22f, 0.24f, 0.29f, 1.00f);
        c[ImGuiCol_FrameBg] = ImVec4(0.16f, 0.18f, 0.22f, 1.00f);
        c[ImGuiCol_FrameBgHovered] = ImVec4(0.21f, 0.24f, 0.30f, 1.00f);
        c[ImGuiCol_FrameBgActive] = ImVec4(0.24f, 0.28f, 0.35f, 1.00f);
        c[ImGuiCol_TitleBg] = ImVec4(0.08f, 0.09f, 0.11f, 1.00f);
        c[ImGuiCol_TitleBgActive] = ImVec4(0.11f, 0.13f, 0.16f, 1.00f);
        c[ImGuiCol_Button] = ImVec4(0.20f, 0.36f, 0.62f, 0.85f);
        c[ImGuiCol_ButtonHovered] = ImVec4(0.26f, 0.45f, 0.76f, 1.00f);
        c[ImGuiCol_ButtonActive] = ImVec4(0.17f, 0.32f, 0.56f, 1.00f);
        c[ImGuiCol_Header] = ImVec4(0.22f, 0.38f, 0.62f, 0.45f);
        c[ImGuiCol_HeaderHovered] = ImVec4(0.26f, 0.44f, 0.72f, 0.65f);
        c[ImGuiCol_HeaderActive] = ImVec4(0.28f, 0.48f, 0.78f, 0.85f);
        c[ImGuiCol_Tab] = ImVec4(0.15f, 0.17f, 0.21f, 1.00f);
        c[ImGuiCol_TabHovered] = ImVec4(0.24f, 0.42f, 0.68f, 1.00f);
        c[ImGuiCol_TabSelected] = ImVec4(0.21f, 0.38f, 0.64f, 1.00f);
        c[ImGuiCol_TableHeaderBg] = ImVec4(0.15f, 0.17f, 0.21f, 1.00f);
        c[ImGuiCol_TableRowBg] = ImVec4(0.11f, 0.12f, 0.15f, 0.60f);
        c[ImGuiCol_TableRowBgAlt] = ImVec4(0.13f, 0.15f, 0.18f, 0.60f);
    }

    style.ScaleAllSizes(dpiScale);

    if (g_hWnd) {
        BOOL darkModeWin = darkTheme ? TRUE : FALSE;
        DwmSetWindowAttribute(g_hWnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &darkModeWin, sizeof(darkModeWin));
    }
}

// ============================================================================
// Application State & Config
// ============================================================================
struct AppState {
    DriverController controller;
    DriverServiceState serviceState = DriverServiceState::Unknown;
    FG_STATS_REPLY driverStats{};
    bool hasDriverStats = false;

    std::wstring sysPath;
    std::string sysPathUtf8;
    std::wstring configPath;

    std::vector<WatchedFolderItem> folders;
    std::vector<AppEventItem> events;
    std::vector<size_t> filteredIndices;
    bool filterDirty = true;

    // UI Settings
    bool darkTheme = true;
    bool minimizeToTray = true;
    bool trayAlerts = true;
    bool openHtmlAfterExport = true;
    bool autoScroll = true;
    bool isPaused = false;
    int maxEventsInMemory = 20000;

    // Event Filters
    char searchBuf[256]{};
    bool showCreated = true;
    bool showModified = true;
    bool showDeleted = true;
    bool showRenamed = true;
    int selectedFolderFilter = 0; // 0 = All folders, 1..N = folders[i-1]
    uint64_t selectedEventId = 0;

    // Export options
    bool exportOnlyFiltered = false;

    // Status message banner
    std::string statusMessage;
    bool statusIsError = false;

    // Analytics rolling 30-second buckets
    std::array<float, 30> eventsPerSecondHistory{};
    std::chrono::steady_clock::time_point lastSecondTick = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point lastStatusPoll = std::chrono::steady_clock::now();
    uint32_t currentSecondCount = 0;
};

static std::wstring GetExeDirectory() {
    wchar_t buf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return std::filesystem::path(buf).parent_path().wstring();
}

static void SetStatus(AppState& st, const std::string& msg, bool isError = false) {
    st.statusMessage = msg;
    st.statusIsError = isError;
}

static void SaveConfig(const AppState& st) {
    std::ofstream out(st.configPath, std::ios::trunc);
    if (!out.is_open()) return;

    out << "OPT|dark=" << (st.darkTheme ? 1 : 0)
        << "|tray=" << (st.minimizeToTray ? 1 : 0)
        << "|alerts=" << (st.trayAlerts ? 1 : 0)
        << "|openhtml=" << (st.openHtmlAfterExport ? 1 : 0)
        << "|maxevents=" << st.maxEventsInMemory << "\n";

    if (!st.sysPathUtf8.empty()) {
        out << "SYS|" << st.sysPathUtf8 << "\n";
    }

    for (const auto& f : st.folders) {
        out << "FOLDER|" << (f.enabled ? 1 : 0)
            << "|" << (f.includeSubfolders ? 1 : 0)
            << "|" << DriverController::WideToUtf8(f.winPath) << "\n";
    }
}

static void LoadConfig(AppState& st) {
    st.configPath = (std::filesystem::path(GetExeDirectory()) / L"FolderGuard.cfg").wstring();
    std::ifstream in(st.configPath);
    if (!in.is_open()) return;

    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("OPT|", 0) == 0) {
            if (line.find("dark=0") != std::string::npos) st.darkTheme = false;
            if (line.find("dark=1") != std::string::npos) st.darkTheme = true;
            if (line.find("tray=0") != std::string::npos) st.minimizeToTray = false;
            if (line.find("tray=1") != std::string::npos) st.minimizeToTray = true;
            if (line.find("alerts=0") != std::string::npos) st.trayAlerts = false;
            if (line.find("alerts=1") != std::string::npos) st.trayAlerts = true;
            if (line.find("openhtml=0") != std::string::npos) st.openHtmlAfterExport = false;
            if (line.find("openhtml=1") != std::string::npos) st.openHtmlAfterExport = true;
            auto pos = line.find("maxevents=");
            if (pos != std::string::npos) {
                int val = std::atoi(line.c_str() + pos + 10);
                if (val >= 1000 && val <= 100000) st.maxEventsInMemory = val;
            }
        }
        else if (line.rfind("SYS|", 0) == 0) {
            std::string p = line.substr(4);
            std::wstring wp = DriverController::Utf8ToWide(p);
            std::error_code ec;
            if (!wp.empty() && std::filesystem::exists(wp, ec)) {
                st.sysPath = wp;
                st.sysPathUtf8 = p;
            }
        }
        else if (line.rfind("FOLDER|", 0) == 0 && st.folders.size() < FG_MAX_WATCH_FOLDERS) {
            // FOLDER|<enabled>|<sub>|<utf8Path>
            std::stringstream ss(line);
            std::string tag, sEn, sSub, sPath;
            std::getline(ss, tag, '|');
            std::getline(ss, sEn, '|');
            std::getline(ss, sSub, '|');
            std::getline(ss, sPath);
            if (!sPath.empty()) {
                WatchedFolderItem item;
                item.winPath = DriverController::Utf8ToWide(sPath);
                item.ntPath = st.controller.DosPathToNtPath(item.winPath);
                item.enabled = (sEn != "0");
                item.includeSubfolders = (sSub != "0");
                st.folders.push_back(std::move(item));
            }
        }
    }
}

static bool SyncFoldersToDriver(AppState& st, std::string& outError) {
    if (!st.controller.IsPortConnected()) {
        outError = "Порт драйвера не підключено.";
        return false;
    }
    if (!st.controller.SendClearFolders(outError)) {
        return false;
    }
    for (auto& f : st.folders) {
        f.ntPath = st.controller.DosPathToNtPath(f.winPath);
        if (f.enabled) {
            if (!st.controller.SendAddFolder(f.winPath, f.includeSubfolders, outError)) {
                return false;
            }
        }
    }
    if (!st.controller.SendSetPaused(st.isPaused, outError)) {
        return false;
    }
    return true;
}

static void RebuildFilteredIndices(AppState& st) {
    st.filteredIndices.clear();
    std::wstring needleW = ToLowerWide(st.searchBuf);
    std::wstring folderFilterLowerW;
    if (st.selectedFolderFilter > 0 && st.selectedFolderFilter <= static_cast<int>(st.folders.size())) {
        folderFilterLowerW = st.folders[st.selectedFolderFilter - 1].winPath;
        if (!folderFilterLowerW.empty()) {
            CharLowerBuffW(folderFilterLowerW.data(), static_cast<DWORD>(folderFilterLowerW.size()));
        }
    }

    for (size_t i = 0; i < st.events.size(); ++i) {
        const auto& ev = st.events[i];
        if (ev.eventType == FgEventCreated && !st.showCreated) continue;
        if (ev.eventType == FgEventModified && !st.showModified) continue;
        if (ev.eventType == FgEventDeleted && !st.showDeleted) continue;
        if (ev.eventType == FgEventRenamed && !st.showRenamed) continue;

        if (!folderFilterLowerW.empty()) {
            std::wstring pW = ToLowerWide(ev.pathUtf8);
            std::wstring npW = ToLowerWide(ev.newPathUtf8);
            if (pW.find(folderFilterLowerW) == std::wstring::npos &&
                npW.find(folderFilterLowerW) == std::wstring::npos) {
                continue;
            }
        }

        if (!needleW.empty()) {
            bool match = ContainsCaseInsensitive(ev.pathUtf8, needleW) ||
                ContainsCaseInsensitive(ev.newPathUtf8, needleW) ||
                ContainsCaseInsensitive(ev.processName, needleW) ||
                ContainsCaseInsensitive(std::to_string(ev.processId), needleW);
            if (!match) continue;
        }

        st.filteredIndices.push_back(i);
    }
    st.filterDirty = false;
}

static std::vector<AppEventItem> GetEventsForExport(const AppState& st) {
    if (!st.exportOnlyFiltered) {
        return st.events;
    }
    std::vector<AppEventItem> res;
    res.reserve(st.filteredIndices.size());
    for (size_t idx : st.filteredIndices) {
        if (idx < st.events.size()) {
            res.push_back(st.events[idx]);
        }
    }
    return res;
}

// ============================================================================
// UI Panels
// ============================================================================
static void RenderTopControlBar(AppState& st) {
    ImGui::BeginChild("TopControlBar", ImVec2(0, 92), ImGuiChildFlags_Borders);

    bool connected = st.controller.IsPortConnected();
    bool running = (st.serviceState == DriverServiceState::Running);
    bool installed = (st.serviceState != DriverServiceState::NotInstalled &&
        st.serviceState != DriverServiceState::Unknown);

    // Row 1: Status Indicators + Driver Lifecycle Buttons
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Служба драйвера:");
    ImGui::SameLine();

    ImVec4 stateColor = ImVec4(0.75f, 0.75f, 0.75f, 1.0f);
    if (st.serviceState == DriverServiceState::Running) stateColor = ImVec4(0.25f, 0.85f, 0.45f, 1.0f);
    else if (st.serviceState == DriverServiceState::Stopped) stateColor = ImVec4(0.95f, 0.70f, 0.25f, 1.0f);
    else if (st.serviceState == DriverServiceState::NotInstalled) stateColor = ImVec4(0.92f, 0.35f, 0.35f, 1.0f);
    ImGui::TextColored(stateColor, "[%s]", DriverController::StateToLabel(st.serviceState));

    ImGui::SameLine();
    ImGui::TextUnformatted(" |  Порт зв'язку:");
    ImGui::SameLine();
    if (connected) {
        ImGui::TextColored(ImVec4(0.25f, 0.85f, 0.45f, 1.0f), "[Підключено]");
    }
    else {
        ImGui::TextColored(ImVec4(0.92f, 0.35f, 0.35f, 1.0f), "[Відключено]");
    }

    ImGui::SameLine();
    ImGui::TextUnformatted(" |  Моніторинг:");
    ImGui::SameLine();
    if (!connected) {
        ImGui::TextDisabled("[Очікування]");
    }
    else if (st.isPaused) {
        ImGui::TextColored(ImVec4(0.95f, 0.70f, 0.25f, 1.0f), "[ПАУЗА]");
    }
    else {
        ImGui::TextColored(ImVec4(0.25f, 0.85f, 0.45f, 1.0f), "[АКТИВНИЙ]");
    }

    // .sys path selector on the right of row 1
    ImGui::SameLine(0.0f, 20.0f);
    ImGui::TextDisabled("Драйвер: %s", st.sysPathUtf8.empty() ? "(не знайдено)" : st.sysPathUtf8.c_str());
    ImGui::SameLine();
    if (ImGui::SmallButton("Обрати .sys...")) {
        std::wstring picked;
        if (PickSysFileDialog(g_hWnd, picked)) {
            st.sysPath = picked;
            st.sysPathUtf8 = DriverController::WideToUtf8(picked);
            SaveConfig(st);
            SetStatus(st, "Шлях до драйвера оновлено.");
        }
    }

    // Row 2: Action buttons
    ImGui::BeginDisabled(installed);
    if (ImGui::Button("1. Встановити драйвер")) {
        std::string err;
        if (st.sysPath.empty()) {
            SetStatus(st, "Файл FolderGuardDriver.sys не обрано!", true);
        }
        else if (st.controller.InstallDriver(st.sysPath, err)) {
            st.serviceState = st.controller.QueryServiceState();
            SetStatus(st, "Драйвер успішно зареєстровано в SCM.");
        }
        else {
            SetStatus(st, "Помилка встановлення: " + err, true);
        }
    }
    ImGui::EndDisabled();
    ImGui::SameLine();

    ImGui::BeginDisabled(running);
    if (ImGui::Button("2. Запустити")) {
        std::string err;
        if (!installed && !st.sysPath.empty()) {
            st.controller.InstallDriver(st.sysPath, err);
        }
        if (st.controller.StartDriver(err)) {
            st.serviceState = st.controller.QueryServiceState();
            if (st.controller.ConnectPort(err)) {
                SyncFoldersToDriver(st, err);
                SetStatus(st, "Драйвер запущено, порт підключено, папки синхронізовано.");
            }
            else {
                SetStatus(st, "Драйвер запущено, але порт не підключився: " + err, true);
            }
        }
        else {
            SetStatus(st, "Помилка запуску: " + err, true);
        }
    }
    ImGui::EndDisabled();
    ImGui::SameLine();

    ImGui::BeginDisabled(!running && !connected);
    if (ImGui::Button("3. Зупинити")) {
        std::string err;
        st.controller.DisconnectPort();
        if (st.controller.StopDriver(err)) {
            st.serviceState = st.controller.QueryServiceState();
            st.hasDriverStats = false;
            SetStatus(st, "Драйвер безпечно зупинено.");
        }
        else {
            SetStatus(st, "Помилка зупинки: " + err, true);
        }
    }
    ImGui::EndDisabled();
    ImGui::SameLine();

    ImGui::BeginDisabled(!installed || running);
    if (ImGui::Button("4. Видалити з SCM")) {
        std::string err;
        st.controller.DisconnectPort();
        if (st.controller.UninstallDriver(err)) {
            st.serviceState = st.controller.QueryServiceState();
            SetStatus(st, "Службу драйвера видалено з реєстру SCM.");
        }
        else {
            SetStatus(st, "Помилка видалення: " + err, true);
        }
    }
    ImGui::EndDisabled();
    ImGui::SameLine(0.0f, 18.0f);

    if (!connected) {
        ImGui::BeginDisabled(!running);
        if (ImGui::Button("Підкл. порт")) {
            std::string err;
            if (st.controller.ConnectPort(err)) {
                SyncFoldersToDriver(st, err);
                SetStatus(st, "Порт підключено.");
            }
            else {
                SetStatus(st, "Помилка підключення: " + err, true);
            }
        }
        ImGui::EndDisabled();
    }
    else {
        if (ImGui::Button("Відкл. порт")) {
            st.controller.DisconnectPort();
            SetStatus(st, "Порт відключено.");
        }
    }

    ImGui::SameLine();
    ImGui::BeginDisabled(!connected);
    if (ImGui::Button(st.isPaused ? "Відновити моніторинг" : "Пауза моніторингу")) {
        st.isPaused = !st.isPaused;
        g_isPausedGlobal = st.isPaused;
        std::string err;
        if (!st.controller.SendSetPaused(st.isPaused, err)) {
            SetStatus(st, "Помилка паузи: " + err, true);
        }
        else {
            SetStatus(st, st.isPaused ? "Моніторинг призупинено." : "Моніторинг відновлено.");
        }
    }
    ImGui::EndDisabled();

    // Status message on right side
    if (!st.statusMessage.empty()) {
        ImGui::SameLine(0.0f, 16.0f);
        ImVec4 msgCol = st.statusIsError ? ImVec4(0.95f, 0.35f, 0.35f, 1.0f) : ImVec4(0.55f, 0.85f, 0.98f, 1.0f);
        ImGui::TextColored(msgCol, "%s", st.statusMessage.c_str());
    }

    ImGui::EndChild();
}

static void RenderFoldersSidebar(AppState& st) {
    ImGui::BeginChild("FoldersSidebar", ImVec2(320, 0), ImGuiChildFlags_Borders);

    ImGui::Text("Керовані папки (%zu / %d)", st.folders.size(), FG_MAX_WATCH_FOLDERS);
    ImGui::Separator();

    ImGui::BeginDisabled(st.folders.size() >= FG_MAX_WATCH_FOLDERS);
    if (ImGui::Button("+ Додати папку", ImVec2(-1, 30))) {
        std::wstring picked;
        if (PickFolderDialog(g_hWnd, picked)) {
            // Normalize trailing slash (keep C:\ as is, strip trailing \ for others)
            while (picked.size() > 3 && (picked.back() == L'\\' || picked.back() == L'/')) {
                picked.pop_back();
            }
            bool duplicate = false;
            for (const auto& f : st.folders) {
                if (_wcsicmp(f.winPath.c_str(), picked.c_str()) == 0) {
                    duplicate = true;
                    break;
                }
            }
            if (duplicate) {
                SetStatus(st, "Ця папка вже є у списку.", true);
            }
            else {
                WatchedFolderItem item;
                item.winPath = picked;
                item.ntPath = st.controller.DosPathToNtPath(picked);
                item.includeSubfolders = true;
                item.enabled = true;
                st.folders.push_back(item);
                SaveConfig(st);
                st.filterDirty = true;

                if (st.controller.IsPortConnected()) {
                    std::string err;
                    if (st.controller.SendAddFolder(item.winPath, item.includeSubfolders, err)) {
                        SetStatus(st, "Папку додано та передано драйверу.");
                    }
                    else {
                        SetStatus(st, "Папку додано, помилка драйвера: " + err, true);
                    }
                }
                else {
                    SetStatus(st, "Папку додано (застосується після запуску драйвера).");
                }
            }
        }
    }
    ImGui::EndDisabled();

    ImGui::BeginDisabled(!st.controller.IsPortConnected());
    if (ImGui::Button("Синхронізувати з драйвером", ImVec2(-1, 0))) {
        std::string err;
        if (SyncFoldersToDriver(st, err)) {
            SetStatus(st, "Список папок синхронізовано з драйвером.");
        }
        else {
            SetStatus(st, "Помилка синхронізації: " + err, true);
        }
    }
    ImGui::EndDisabled();

    ImGui::Spacing();
    ImGui::BeginChild("FoldersListRegion", ImVec2(0, 0), ImGuiChildFlags_None);

    int removeIndex = -1;
    for (int i = 0; i < static_cast<int>(st.folders.size()); ++i) {
        auto& f = st.folders[i];
        ImGui::PushID(i);
        ImGui::BeginChild("FolderCard", ImVec2(0, 74), ImGuiChildFlags_Borders);

        std::string pathUtf8 = DriverController::WideToUtf8(f.winPath);
        bool changed = false;

        if (ImGui::Checkbox("##en", &f.enabled)) {
            changed = true;
            if (st.controller.IsPortConnected()) {
                std::string err;
                if (f.enabled) {
                    st.controller.SendAddFolder(f.winPath, f.includeSubfolders, err);
                }
                else {
                    st.controller.SendRemoveFolder(f.winPath, err);
                }
            }
        }
        ImGui::SameLine();

        if (!f.enabled) ImGui::BeginDisabled();
        ImGui::TextUnformatted(pathUtf8.c_str());
        if (!f.enabled) ImGui::EndDisabled();

        if (ImGui::IsItemHovered()) {
            std::string ntUtf8 = DriverController::WideToUtf8(f.ntPath);
            ImGui::SetTooltip("Win32: %s\nNT: %s", pathUtf8.c_str(), ntUtf8.c_str());
        }

        if (ImGui::Checkbox("Підпапки", &f.includeSubfolders)) {
            changed = true;
            if (f.enabled && st.controller.IsPortConnected()) {
                std::string err;
                st.controller.SendAddFolder(f.winPath, f.includeSubfolders, err);
            }
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Відкрити")) {
            ShellExecuteW(nullptr, L"open", f.winPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Видалити")) {
            removeIndex = i;
        }

        if (changed) SaveConfig(st);
        ImGui::EndChild();
        ImGui::PopID();
    }

    if (removeIndex >= 0 && removeIndex < static_cast<int>(st.folders.size())) {
        std::wstring removedPath = st.folders[removeIndex].winPath;
        st.folders.erase(st.folders.begin() + removeIndex);
        if (st.selectedFolderFilter > static_cast<int>(st.folders.size())) {
            st.selectedFolderFilter = 0;
        }
        SaveConfig(st);
        st.filterDirty = true;
        if (st.controller.IsPortConnected()) {
            std::string err;
            st.controller.SendRemoveFolder(removedPath, err);
        }
        SetStatus(st, "Папку видалено зі спостереження.");
    }

    if (st.folders.empty()) {
        ImGui::Spacing();
        ImGui::TextWrapped("Список порожній. Натисніть '+ Додати папку', щоб вибрати директорію для моніторингу (наприклад, C:\\TestMonitor).");
    }

    ImGui::EndChild();
    ImGui::EndChild();
}

static void RenderLiveEventsTab(AppState& st) {
    // Filter toolbar
    ImGui::SetNextItemWidth(250.0f);
    if (ImGui::InputTextWithHint("##search", "Пошук за шляхом, процесом або PID...", st.searchBuf, sizeof(st.searchBuf))) {
        st.filterDirty = true;
    }
    ImGui::SameLine();

    if (ImGui::Checkbox("Створення", &st.showCreated))  st.filterDirty = true;
    ImGui::SameLine();
    if (ImGui::Checkbox("Зміна", &st.showModified))     st.filterDirty = true;
    ImGui::SameLine();
    if (ImGui::Checkbox("Видалення", &st.showDeleted))  st.filterDirty = true;
    ImGui::SameLine();
    if (ImGui::Checkbox("Перейменування", &st.showRenamed)) st.filterDirty = true;

    // Folder filter combo + controls
    ImGui::SetNextItemWidth(250.0f);
    std::string previewLabel = "Усі керовані папки";
    if (st.selectedFolderFilter > 0 && st.selectedFolderFilter <= static_cast<int>(st.folders.size())) {
        previewLabel = DriverController::WideToUtf8(st.folders[st.selectedFolderFilter - 1].winPath);
    }
    if (ImGui::BeginCombo("##folderFilter", previewLabel.c_str())) {
        if (ImGui::Selectable("Усі керовані папки", st.selectedFolderFilter == 0)) {
            st.selectedFolderFilter = 0;
            st.filterDirty = true;
        }
        for (int i = 0; i < static_cast<int>(st.folders.size()); ++i) {
            std::string lbl = DriverController::WideToUtf8(st.folders[i].winPath);
            if (ImGui::Selectable(lbl.c_str(), st.selectedFolderFilter == (i + 1))) {
                st.selectedFolderFilter = i + 1;
                st.filterDirty = true;
            }
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    ImGui::Checkbox("Автопрокрутка", &st.autoScroll);
    ImGui::SameLine();
    if (ImGui::Button("Очистити журнал")) {
        st.events.clear();
        st.filteredIndices.clear();
        st.selectedEventId = 0;
        st.filterDirty = false;
    }
    ImGui::SameLine();
    if (st.filterDirty) {
        RebuildFilteredIndices(st);
    }
    ImGui::TextDisabled("Показано: %zu з %zu", st.filteredIndices.size(), st.events.size());

    // Reserve height for bottom detail inspector
    float inspectorHeight = 108.0f;
    float tableHeight = std::max(160.0f, ImGui::GetContentRegionAvail().y - inspectorHeight - 8.0f);

    ImGuiTableFlags tableFlags =
        ImGuiTableFlags_Resizable |
        ImGuiTableFlags_RowBg |
        ImGuiTableFlags_BordersInnerV |
        ImGuiTableFlags_ScrollY |
        ImGuiTableFlags_SizingStretchProp;

    if (ImGui::BeginTable("EventsTable", 6, tableFlags, ImVec2(0, tableHeight))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("#", ImGuiTableColumnFlags_WidthFixed, 54.0f);
        ImGui::TableSetupColumn("Час", ImGuiTableColumnFlags_WidthFixed, 102.0f);
        ImGui::TableSetupColumn("Подія", ImGuiTableColumnFlags_WidthFixed, 118.0f);
        ImGui::TableSetupColumn("Тип", ImGuiTableColumnFlags_WidthFixed, 62.0f);
        ImGui::TableSetupColumn("Процес (PID)", ImGuiTableColumnFlags_WidthFixed, 165.0f);
        ImGui::TableSetupColumn("Шлях та деталі", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();

        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(st.filteredIndices.size()));
        while (clipper.Step()) {
            for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
                const auto& ev = st.events[st.filteredIndices[row]];
                ImGui::PushID(static_cast<int>(ev.id & 0x7FFFFFFF));
                ImGui::TableNextRow();

                bool isSelected = (st.selectedEventId == ev.id);

                ImGui::TableSetColumnIndex(0);
                char idBuf[32];
                snprintf(idBuf, sizeof(idBuf), "%llu", static_cast<unsigned long long>(ev.id));
                if (ImGui::Selectable(idBuf, isSelected, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap)) {
                    st.selectedEventId = ev.id;
                }

                if (ImGui::BeginPopupContextItem("EventRowCtx")) {
                    st.selectedEventId = ev.id;
                    if (ImGui::MenuItem("Копіювати шлях")) {
                        CopyTextToClipboard(g_hWnd, ev.pathUtf8);
                    }
                    if (!ev.newPathUtf8.empty() && ImGui::MenuItem("Копіювати новий шлях")) {
                        CopyTextToClipboard(g_hWnd, ev.newPathUtf8);
                    }
                    if (ImGui::MenuItem("Показати у Провіднику")) {
                        OpenInExplorer(!ev.newPathUtf8.empty() ? ev.newPathUtf8 : ev.pathUtf8);
                    }
                    ImGui::EndPopup();
                }

                ImGui::TableSetColumnIndex(1);
                ImGui::TextUnformatted(ev.timeLocal.c_str());

                ImGui::TableSetColumnIndex(2);
                ImGui::TextColored(EventTypeColor(ev.eventType, st.darkTheme), "%s", EventTypeLabelUa(ev.eventType));

                ImGui::TableSetColumnIndex(3);
                ImGui::TextUnformatted(ev.isDirectory ? "Папка" : "Файл");

                ImGui::TableSetColumnIndex(4);
                ImGui::Text("%s (%lu)", ev.processName.c_str(), ev.processId);

                ImGui::TableSetColumnIndex(5);
                std::string flagsStr = FormatExtraFlags(ev.extraFlags);
                bool movedIn = (ev.extraFlags & FG_FLAG_MOVED_IN) != 0;
                if (!ev.newPathUtf8.empty()) {
                    const std::string& fromPath = movedIn ? ev.newPathUtf8 : ev.pathUtf8;
                    const std::string& toPath = movedIn ? ev.pathUtf8 : ev.newPathUtf8;
                    if (!flagsStr.empty()) {
                        ImGui::Text("%s  %s -> %s", flagsStr.c_str(), fromPath.c_str(), toPath.c_str());
                    }
                    else {
                        ImGui::Text("%s -> %s", fromPath.c_str(), toPath.c_str());
                    }
                }
                else {
                    if (!flagsStr.empty()) {
                        ImGui::Text("%s  %s", flagsStr.c_str(), ev.pathUtf8.c_str());
                    }
                    else {
                        ImGui::TextUnformatted(ev.pathUtf8.c_str());
                    }
                }

                ImGui::PopID();
            }
        }

        if (st.autoScroll && ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 20.0f) {
            ImGui::SetScrollHereY(1.0f);
        }

        ImGui::EndTable();
    }

    // Bottom detail inspector
    ImGui::BeginChild("EventInspector", ImVec2(0, 0), ImGuiChildFlags_Borders);
    const AppEventItem* sel = nullptr;
    if (st.selectedEventId != 0) {
        for (const auto& ev : st.events) {
            if (ev.id == st.selectedEventId) {
                sel = &ev;
                break;
            }
        }
    }
    if (sel) {
        ImGui::TextColored(EventTypeColor(sel->eventType, st.darkTheme), "[#%llu] %s",
            static_cast<unsigned long long>(sel->id), EventTypeLabelUa(sel->eventType));
        ImGui::SameLine();
        ImGui::Text("|  Час: %s  |  Процес: %s (PID %lu)  |  Об'єкт: %s",
            sel->dateTimeLocal.c_str(), sel->processName.c_str(), sel->processId,
            sel->isDirectory ? "Папка" : "Файл");

        bool selMovedIn = (sel->extraFlags & FG_FLAG_MOVED_IN) != 0;
        ImGui::Text("%s: %s", selMovedIn ? "Куди (у папку)" : "Шлях", sel->pathUtf8.c_str());
        if (!sel->newPathUtf8.empty()) {
            ImGui::Text("%s: %s", selMovedIn ? "Звідки переміщено" : "Новий шлях", sel->newPathUtf8.c_str());
        }
        std::string fl = FormatExtraFlags(sel->extraFlags);
        if (!fl.empty()) {
            ImGui::TextDisabled("Прапори ядра: %s", fl.c_str());
        }
    }
    else {
        ImGui::TextDisabled("Оберіть рядок у таблиці подій для перегляду повної інформації (ПКМ — меню швидких дій).");
    }
    ImGui::EndChild();
}

static void RenderAnalyticsTab(AppState& st) {
    size_t cntCreated = 0, cntModified = 0, cntDeleted = 0, cntRenamed = 0;
    std::unordered_map<std::string, size_t> procCounts;
    std::unordered_map<std::string, size_t> folderCounts;

    for (const auto& ev : st.events) {
        switch (ev.eventType) {
        case FgEventCreated:  ++cntCreated;  break;
        case FgEventModified: ++cntModified; break;
        case FgEventDeleted:  ++cntDeleted;  break;
        case FgEventRenamed:  ++cntRenamed;  break;
        }
        procCounts[ev.processName + " (" + std::to_string(ev.processId) + ")"]++;
        std::filesystem::path p(DriverController::Utf8ToWide(ev.pathUtf8));
        if (p.has_parent_path()) {
            folderCounts[DriverController::WideToUtf8(p.parent_path().wstring())]++;
        }
    }

    // KPI Cards Row
    float totalW = ImGui::GetContentRegionAvail().x;
    float cardW = (totalW - 32.0f) / 5.0f;

    auto drawKpi = [&](const char* title, size_t val, ImVec4 col) {
        ImGui::BeginChild(title, ImVec2(cardW, 74), ImGuiChildFlags_Borders);
        ImGui::TextDisabled("%s", title);
        ImGui::SetWindowFontScale(1.45f);
        ImGui::TextColored(col, "%zu", val);
        ImGui::SetWindowFontScale(1.0f);
        ImGui::EndChild();
        };

    drawKpi("Всього подій", st.events.size(), ImVec4(0.85f, 0.88f, 0.94f, 1.0f));
    ImGui::SameLine();
    drawKpi("Створено", cntCreated, EventTypeColor(FgEventCreated, st.darkTheme));
    ImGui::SameLine();
    drawKpi("Змінено", cntModified, EventTypeColor(FgEventModified, st.darkTheme));
    ImGui::SameLine();
    drawKpi("Видалено", cntDeleted, EventTypeColor(FgEventDeleted, st.darkTheme));
    ImGui::SameLine();
    drawKpi("Перейменовано", cntRenamed, EventTypeColor(FgEventRenamed, st.darkTheme));

    ImGui::Spacing();

    // Kernel Driver Stats + Activity Plot
    ImGui::BeginChild("KernelStatsBox", ImVec2(totalW * 0.45f, 265), ImGuiChildFlags_Borders);
    ImGui::Text("Телеметрія драйвера ядра (Minifilter):");
    ImGui::Separator();
    if (st.hasDriverStats) {
        ImGui::Text("Активних папок у драйвері: %lu", st.driverStats.ActiveFolderCount);
        ImGui::Text("Стан фільтра: %s", st.driverStats.IsPaused ? "Призупинено" : "Активний");
        ImGui::Text("Передано подій із ядра: %lld", st.driverStats.TotalEventsSent);
        ImGui::Text("Втрачено (переповнення): %lld", st.driverStats.TotalEventsDropped);
    }
    else {
        ImGui::TextDisabled("Підключіть драйвер, щоб отримувати статистику з рівня ядра.");
    }
    ImGui::Spacing();
    ImGui::Text("Розподіл за типами:");
    float totalF = static_cast<float>(std::max<size_t>(1, st.events.size()));
    ImGui::ProgressBar(static_cast<float>(cntCreated) / totalF, ImVec2(-1, 0), ("Створено: " + std::to_string(cntCreated)).c_str());
    ImGui::ProgressBar(static_cast<float>(cntModified) / totalF, ImVec2(-1, 0), ("Змінено: " + std::to_string(cntModified)).c_str());
    ImGui::ProgressBar(static_cast<float>(cntDeleted) / totalF, ImVec2(-1, 0), ("Видалено: " + std::to_string(cntDeleted)).c_str());
    ImGui::ProgressBar(static_cast<float>(cntRenamed) / totalF, ImVec2(-1, 0), ("Перейменовано: " + std::to_string(cntRenamed)).c_str());
    ImGui::EndChild();

    ImGui::SameLine();

    ImGui::BeginChild("ActivityGraphBox", ImVec2(0, 265), ImGuiChildFlags_Borders);
    ImGui::Text("Частота подій за останні 30 секунд (подій/сек):");
    ImGui::Separator();
    float maxVal = 5.0f;
    for (float v : st.eventsPerSecondHistory) {
        if (v > maxVal) maxVal = v;
    }
    ImGui::PlotHistogram("##eps", st.eventsPerSecondHistory.data(),
        static_cast<int>(st.eventsPerSecondHistory.size()), 0, nullptr, 0.0f, maxVal * 1.2f,
        ImVec2(-1, 210));
    ImGui::EndChild();

    ImGui::Spacing();

    // Top Processes & Top Folders
    auto sortTop = [](const std::unordered_map<std::string, size_t>& m) {
        std::vector<std::pair<std::string, size_t>> vec(m.begin(), m.end());
        std::sort(vec.begin(), vec.end(), [](const auto& a, const auto& b) {
            return a.second > b.second;
            });
        if (vec.size() > 10) vec.resize(10);
        return vec;
        };

    auto topProcs = sortTop(procCounts);
    auto topFolders = sortTop(folderCounts);

    ImGui::BeginChild("TopProcsBox", ImVec2(totalW * 0.45f, 0), ImGuiChildFlags_Borders);
    ImGui::Text("Топ-10 найактивніших процесів:");
    ImGui::Separator();
    if (ImGui::BeginTable("TopProcTbl", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Процес (PID)", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Подій", ImGuiTableColumnFlags_WidthFixed, 70.0f);
        ImGui::TableHeadersRow();
        for (const auto& [name, count] : topProcs) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextUnformatted(name.c_str());
            ImGui::TableSetColumnIndex(1);
            ImGui::Text("%zu", count);
        }
        ImGui::EndTable();
    }
    ImGui::EndChild();

    ImGui::SameLine();

    ImGui::BeginChild("TopFoldersBox", ImVec2(0, 0), ImGuiChildFlags_Borders);
    ImGui::Text("Топ-10 директорій за кількістю змін:");
    ImGui::Separator();
    if (ImGui::BeginTable("TopFldTbl", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Директорія", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Подій", ImGuiTableColumnFlags_WidthFixed, 70.0f);
        ImGui::TableHeadersRow();
        for (const auto& [path, count] : topFolders) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextUnformatted(path.c_str());
            ImGui::TableSetColumnIndex(1);
            ImGui::Text("%zu", count);
        }
        ImGui::EndTable();
    }
    ImGui::EndChild();
}

static void RenderExportAndSettingsTab(AppState& st, float dpiScale) {
    ImGui::BeginChild("ExportCard", ImVec2(0, 210), ImGuiChildFlags_Borders);
    ImGui::Text("Експорт журналу подій та статистики:");
    ImGui::Separator();

    ImGui::Checkbox("Експортувати лише відфільтровані події", &st.exportOnlyFiltered);
    ImGui::SameLine(0.0f, 20.0f);
    if (ImGui::Checkbox("Автоматично відкривати HTML-звіт у браузері", &st.openHtmlAfterExport)) {
        SaveConfig(st);
    }

    auto exportData = GetEventsForExport(st);
    ImGui::TextDisabled("Буде експортовано записів: %zu", exportData.size());
    ImGui::Spacing();

    if (ImGui::Button("Експорт у HTML-звіт...", ImVec2(220, 34))) {
        std::wstring outPath;
        if (SaveFileDialog(g_hWnd, L"Зберегти HTML-звіт", L"HTML файли (*.html)", L"*.html", L"html", L"FolderGuard_Report.html", outPath)) {
            std::string err;
            if (ReportExporter::ExportHtml(outPath, exportData, st.folders, err)) {
                SetStatus(st, "HTML-звіт успішно збережено.");
                if (st.openHtmlAfterExport) {
                    ShellExecuteW(nullptr, L"open", outPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                }
            }
            else {
                SetStatus(st, "Помилка експорту HTML: " + err, true);
            }
        }
    }
    ImGui::SameLine();

    if (ImGui::Button("Експорт у CSV (Excel)...", ImVec2(220, 34))) {
        std::wstring outPath;
        if (SaveFileDialog(g_hWnd, L"Зберегти CSV-таблицю", L"CSV файли (*.csv)", L"*.csv", L"csv", L"FolderGuard_Events.csv", outPath)) {
            std::string err;
            if (ReportExporter::ExportCsv(outPath, exportData, err)) {
                SetStatus(st, "CSV-файл успішно збережено.");
            }
            else {
                SetStatus(st, "Помилка експорту CSV: " + err, true);
            }
        }
    }
    ImGui::SameLine();

    if (ImGui::Button("Експорт у JSON...", ImVec2(220, 34))) {
        std::wstring outPath;
        if (SaveFileDialog(g_hWnd, L"Зберегти JSON", L"JSON файли (*.json)", L"*.json", L"json", L"FolderGuard_Report.json", outPath)) {
            std::string err;
            if (ReportExporter::ExportJson(outPath, exportData, st.folders, err)) {
                SetStatus(st, "JSON-файл успішно збережено.");
            }
            else {
                SetStatus(st, "Помилка експорту JSON: " + err, true);
            }
        }
    }

    ImGui::EndChild();

    ImGui::Spacing();

    ImGui::BeginChild("SettingsCard", ImVec2(0, 0), ImGuiChildFlags_Borders);
    ImGui::Text("Налаштування інтерфейсу та поведінки:");
    ImGui::Separator();

    if (ImGui::Checkbox("Темна тема оформлення (Modern Dark)", &st.darkTheme)) {
        ApplyAppStyle(st.darkTheme, dpiScale);
        SaveConfig(st);
    }

    if (ImGui::Checkbox("Згортати у системний трей замість закриття вікна (хрестик)", &st.minimizeToTray)) {
        g_minimizeToTraySetting = st.minimizeToTray;
        SaveConfig(st);
    }

    if (ImGui::Checkbox("Показувати сповіщення у треї про видалення файлів", &st.trayAlerts)) {
        SaveConfig(st);
    }

    ImGui::SetNextItemWidth(220.0f);
    if (ImGui::SliderInt("Макс. кількість подій у пам'яті", &st.maxEventsInMemory, 2000, 50000)) {
        SaveConfig(st);
    }

    ImGui::Spacing();
    ImGui::TextDisabled("Файл конфігурації: %s", DriverController::WideToUtf8(st.configPath).c_str());
    ImGui::EndChild();
}

// ============================================================================
// Win32 Window Procedure
// ============================================================================
static LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam)) {
        return true;
    }

    switch (msg) {
    case WM_SIZE:
        if (wParam == SIZE_MINIMIZED) {
            if (g_minimizeToTraySetting) {
                ShowWindow(hWnd, SW_HIDE);
            }
            return 0;
        }
        g_ResizeWidth = LOWORD(lParam);
        g_ResizeHeight = HIWORD(lParam);
        return 0;

    case WM_SYSCOMMAND:
        if ((wParam & 0xfff0) == SC_KEYMENU) {
            return 0; // Disable ALT application menu
        }
        break;

    case WM_CLOSE:
        if (!g_forceExit && g_minimizeToTraySetting) {
            ShowWindow(hWnd, SW_HIDE);
            ShowTrayBalloon(L"FolderGuard", L"Програма продовжує працювати у системному треї.");
            return 0;
        }
        DestroyWindow(hWnd);
        return 0;

    case WM_TRAYICON:
        if (lParam == WM_LBUTTONDBLCLK) {
            RestoreFromTray();
        }
        else if (lParam == WM_RBUTTONUP) {
            POINT pt{};
            GetCursorPos(&pt);
            HMENU hMenu = CreatePopupMenu();
            if (hMenu) {
                AppendMenuW(hMenu, MF_STRING, ID_TRAY_OPEN, L"Відкрити FolderGuard");
                AppendMenuW(hMenu, MF_STRING, ID_TRAY_PAUSE, g_isPausedGlobal ? L"Відновити моніторинг" : L"Пауза моніторингу");
                AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
                AppendMenuW(hMenu, MF_STRING, ID_TRAY_EXIT, L"Вихід");
                SetForegroundWindow(hWnd);
                UINT cmd = TrackPopupMenu(hMenu, TPM_RETURNCMD | TPM_NONOTIFY, pt.x, pt.y, 0, hWnd, nullptr);
                DestroyMenu(hMenu);

                if (cmd == ID_TRAY_OPEN) {
                    RestoreFromTray();
                }
                else if (cmd == ID_TRAY_PAUSE) {
                    PostMessageW(hWnd, WM_APP + 200, 0, 0);
                }
                else if (cmd == ID_TRAY_EXIT) {
                    g_forceExit = true;
                    PostMessageW(hWnd, WM_CLOSE, 0, 0);
                }
            }
        }
        return 0;

    case WM_DESTROY:
        RemoveTrayIcon();
        PostQuitMessage(0);
        return 0;
    }

    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

// ============================================================================
// Entry Point
// ============================================================================
int WINAPI wWinMain(
    _In_ HINSTANCE hInstance,
    _In_opt_ HINSTANCE hPrevInstance,
    _In_ PWSTR lpCmdLine,
    _In_ int nCmdShow) {
    (void)hPrevInstance;
    (void)lpCmdLine;
    (void)nCmdShow;

    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    ImGui_ImplWin32_EnableDpiAwareness();

    WNDCLASSEXW wc{
        sizeof(wc),
        CS_CLASSDC,
        WndProc,
        0L,
        0L,
        hInstance,
        LoadIconW(nullptr, IDI_SHIELD),
        LoadCursorW(nullptr, IDC_ARROW),
        nullptr,
        nullptr,
        L"FolderGuardWindowClass",
        LoadIconW(nullptr, IDI_SHIELD)
    };
    RegisterClassExW(&wc);

    g_hWnd = CreateWindowW(
        wc.lpszClassName,
        L"FolderGuard — Системний моніторинг файлової системи (Minifilter)",
        WS_OVERLAPPEDWINDOW,
        100, 100, 1340, 820,
        nullptr, nullptr, wc.hInstance, nullptr
    );

    if (!CreateDeviceD3D(g_hWnd)) {
        CleanupDeviceD3D();
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        if (SUCCEEDED(hrCom)) CoUninitialize();
        return 1;
    }

    ShowWindow(g_hWnd, SW_SHOWDEFAULT);
    UpdateWindow(g_hWnd);
    InitTrayIcon(g_hWnd);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.IniFilename = nullptr; // Don't litter imgui.ini

    UINT dpi = GetDpiForWindow(g_hWnd);
    float dpiScale = (dpi > 0) ? (static_cast<float>(dpi) / 96.0f) : 1.0f;

    // Load Windows Segoe UI with Cyrillic glyph support
    if (GetFileAttributesW(L"C:\\Windows\\Fonts\\segoeui.ttf") != INVALID_FILE_ATTRIBUTES) {
        io.Fonts->AddFontFromFileTTF(
            "C:\\Windows\\Fonts\\segoeui.ttf",
            17.0f * dpiScale,
            nullptr,
            io.Fonts->GetGlyphRangesCyrillic()
        );
    }
    else {
        io.Fonts->AddFontDefault();
    }

    ImGui_ImplWin32_Init(g_hWnd);
    ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);

    // Initialize App State
    AppState state;
    state.sysPath = state.controller.FindDefaultSysPath();
    state.sysPathUtf8 = DriverController::WideToUtf8(state.sysPath);
    LoadConfig(state);
    g_minimizeToTraySetting = state.minimizeToTray;

    ApplyAppStyle(state.darkTheme, dpiScale);
    state.serviceState = state.controller.QueryServiceState();

    // Auto-connect if driver is already running when app opens
    if (state.serviceState == DriverServiceState::Running) {
        std::string err;
        if (state.controller.ConnectPort(err)) {
            SyncFoldersToDriver(state, err);
            SetStatus(state, "Драйвер уже активний; порт автоматично підключено.");
        }
    }

    bool done = false;
    while (!done) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0U, 0U, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                done = true;
            }
            else if (msg.message == WM_APP + 200) {
                if (state.controller.IsPortConnected()) {
                    state.isPaused = !state.isPaused;
                    g_isPausedGlobal = state.isPaused;
                    std::string err;
                    state.controller.SendSetPaused(state.isPaused, err);
                }
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (done) break;

        // Handle resize
        if (g_ResizeWidth != 0 && g_ResizeHeight != 0) {
            CleanupRenderTarget();
            g_pSwapChain->ResizeBuffers(0, g_ResizeWidth, g_ResizeHeight, DXGI_FORMAT_UNKNOWN, 0);
            g_ResizeWidth = g_ResizeHeight = 0;
            CreateRenderTarget();
        }

        // Skip rendering if minimized/hidden to tray to use ~0% CPU
        if (!IsWindowVisible(g_hWnd) || IsIconic(g_hWnd)) {
            Sleep(100);
            continue;
        }

        // Drain incoming kernel events
        std::vector<AppEventItem> incoming;
        state.controller.DrainIncomingEvents(incoming);
        if (!incoming.empty()) {
            state.currentSecondCount += static_cast<uint32_t>(incoming.size());
            bool hasDeleteAlert = false;
            std::string deletedFileSample;

            for (auto& ev : incoming) {
                if (ev.eventType == FgEventDeleted && deletedFileSample.empty()) {
                    hasDeleteAlert = true;
                    deletedFileSample = ev.pathUtf8;
                }
                state.events.push_back(std::move(ev));
            }

            if (static_cast<int>(state.events.size()) > state.maxEventsInMemory) {
                size_t excess = state.events.size() - static_cast<size_t>(state.maxEventsInMemory);
                state.events.erase(state.events.begin(), state.events.begin() + static_cast<ptrdiff_t>(excess));
            }
            state.filterDirty = true;

            if (state.trayAlerts && hasDeleteAlert && !IsWindowVisible(g_hWnd)) {
                ShowTrayBalloon(
                    L"FolderGuard — Виявлено видалення",
                    DriverController::Utf8ToWide(deletedFileSample),
                    NIIF_WARNING
                );
            }
        }

        // Periodic polling (every 500ms) + 1-second histogram shift
        auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - state.lastSecondTick).count() >= 1000) {
            for (size_t i = 0; i + 1 < state.eventsPerSecondHistory.size(); ++i) {
                state.eventsPerSecondHistory[i] = state.eventsPerSecondHistory[i + 1];
            }
            state.eventsPerSecondHistory.back() = static_cast<float>(state.currentSecondCount);
            state.currentSecondCount = 0;
            state.lastSecondTick = now;
        }

        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - state.lastStatusPoll).count() >= 500) {
            state.serviceState = state.controller.QueryServiceState();
            if (state.controller.IsPortConnected()) {
                state.hasDriverStats = state.controller.QueryDriverStats(state.driverStats);
            }
            else {
                state.hasDriverStats = false;
            }
            state.lastStatusPoll = now;
        }

        // Start ImGui frame
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        // Main fullscreen dock-like window
        const ImGuiViewport* viewport = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(viewport->WorkPos);
        ImGui::SetNextWindowSize(viewport->WorkSize);
        ImGuiWindowFlags hostFlags =
            ImGuiWindowFlags_NoDecoration |
            ImGuiWindowFlags_NoMove |
            ImGuiWindowFlags_NoResize |
            ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoBringToFrontOnFocus;

        ImGui::Begin("FolderGuardMainHost", nullptr, hostFlags);

        RenderTopControlBar(state);
        ImGui::Spacing();

        RenderFoldersSidebar(state);
        ImGui::SameLine();

        ImGui::BeginChild("MainWorkspace", ImVec2(0, 0), ImGuiChildFlags_None);
        if (ImGui::BeginTabBar("MainTabs")) {
            if (ImGui::BeginTabItem("Журнал подій (Live)")) {
                RenderLiveEventsTab(state);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Аналітика та статистика")) {
                RenderAnalyticsTab(state);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Експорт та налаштування")) {
                RenderExportAndSettingsTab(state, dpiScale);
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
        ImGui::EndChild();

        ImGui::End();

        // Render
        ImGui::Render();
        const float clearColor[4] = { 0.08f, 0.09f, 0.11f, 1.00f };
        g_pd3dDeviceContext->OMSetRenderTargets(1, &g_mainRenderTargetView, nullptr);
        g_pd3dDeviceContext->ClearRenderTargetView(g_mainRenderTargetView, clearColor);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

        g_pSwapChain->Present(1, 0); // VSync
    }

    SaveConfig(state);
    state.controller.DisconnectPort();

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();

    CleanupDeviceD3D();
    DestroyWindow(g_hWnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    if (SUCCEEDED(hrCom)) CoUninitialize();

    return 0;
}