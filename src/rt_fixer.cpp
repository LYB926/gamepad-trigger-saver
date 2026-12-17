#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#include <windows.h>
#include <mmsystem.h>
#include <shellapi.h>

#include "ViGEm/Client.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cwchar>
#include <cwctype>
#include <mutex>
#include <string>
#include <thread>

namespace {

// -----------------------------------------------------------------------------
// Constants & Window Messages
// -----------------------------------------------------------------------------
constexpr wchar_t kMutexName[] = L"Local\\Xbox1708_RT_Fixer_Mutex";
constexpr wchar_t kWindowClassName[] = L"Xbox1708_RT_Fixer_TrayWnd";
constexpr wchar_t kIniFileName[] = L"rt_fixer.ini";
constexpr wchar_t kIniSection[] = L"Trigger";
constexpr wchar_t kIniKeyRt[] = L"rt_threshold";
constexpr wchar_t kIniKeyLt[] = L"lt_threshold";

constexpr double kMinThreshold = 0.30;
constexpr double kMaxThreshold = 1.00;
constexpr double kDefaultRtThreshold = 0.85;
constexpr double kDefaultLtThreshold = 1.00;

constexpr UINT kTrayIconId = 1;
constexpr UINT WM_APP_TRAY = WM_APP + 1;
constexpr UINT WM_APP_STATE_CHANGED = WM_APP + 2;

enum MenuCommandId : UINT {
    IDM_STATUS = 1000,
    IDM_PRESET_BASE = 1100,
    IDM_NUDGE_PLUS = 1201,
    IDM_NUDGE_MINUS = 1202,
    IDM_EDIT_INI = 1301,
    IDM_RELOAD_INI = 1302,
    IDM_EXIT = 1401,
};

struct RtPreset {
    double value;
    const wchar_t* label;
};

constexpr RtPreset kRtPresets[] = {
    {0.75, L"0.75"},
    {0.80, L"0.80"},
    {0.82, L"0.82"},
    {0.84, L"0.84"},
    {0.85, L"0.85 (推荐)"},
    {0.86, L"0.86"},
    {0.88, L"0.88"},
    {0.90, L"0.90"},
    {1.00, L"1.00 (不补偿)"},
};

// -----------------------------------------------------------------------------
// XInput Dynamic Loading (No static xinput import library dependency)
// -----------------------------------------------------------------------------
struct XInputGamepad {
    WORD wButtons;
    BYTE bLeftTrigger;
    BYTE bRightTrigger;
    SHORT sThumbLX;
    SHORT sThumbLY;
    SHORT sThumbRX;
    SHORT sThumbRY;
};

struct XInputState {
    DWORD dwPacketNumber;
    XInputGamepad Gamepad;
};

struct XInputVibration {
    WORD wLeftMotorSpeed;
    WORD wRightMotorSpeed;
};

using PFN_XInputGetState = DWORD(WINAPI*)(DWORD dwUserIndex, XInputState* pState);
using PFN_XInputSetState = DWORD(WINAPI*)(DWORD dwUserIndex, XInputVibration* pVibration);

struct XInputApi {
    HMODULE module = nullptr;
    PFN_XInputGetState getState = nullptr;
    PFN_XInputSetState setState = nullptr;

    bool Load() {
        static const wchar_t* const kDllNames[] = {
            L"xinput1_4.dll",
            L"xinput1_3.dll",
            L"xinput9_1_0.dll",
        };
        for (const wchar_t* dll : kDllNames) {
            HMODULE mod = LoadLibraryW(dll);
            if (!mod) {
                continue;
            }
            auto fnGet = reinterpret_cast<PFN_XInputGetState>(
                reinterpret_cast<uintptr_t>(GetProcAddress(mod, "XInputGetState")));
            auto fnSet = reinterpret_cast<PFN_XInputSetState>(
                reinterpret_cast<uintptr_t>(GetProcAddress(mod, "XInputSetState")));
            if (fnGet && fnSet) {
                module = mod;
                getState = fnGet;
                setState = fnSet;
                return true;
            }
            FreeLibrary(mod);
        }
        return false;
    }

    void Unload() {
        if (module) {
            FreeLibrary(module);
            module = nullptr;
        }
        getState = nullptr;
        setState = nullptr;
    }
};

// -----------------------------------------------------------------------------
// Trigger Scaling & Config Helpers
// -----------------------------------------------------------------------------
int ThresholdToCeiling(double threshold) {
    return std::clamp(static_cast<int>(std::lround(threshold * 255.0)), 76, 255);
}

double ClampAndRoundThreshold(double value) {
    double clamped = std::clamp(value, kMinThreshold, kMaxThreshold);
    return std::round(clamped * 100.0) / 100.0;
}

BYTE ScaleTrigger(BYTE raw, int ceiling) {
    if (raw == 0) {
        return 0;
    }
    if (static_cast<int>(raw) >= ceiling) {
        return 255;
    }
    return static_cast<BYTE>((static_cast<int>(raw) * 255 + ceiling / 2) / ceiling);
}

bool ParseThresholdStrict(const wchar_t* text, double& outValue) {
    if (!text || *text == L'\0') {
        return false;
    }
    while (*text && std::iswspace(*text)) {
        ++text;
    }
    if (*text == L'\0') {
        return false;
    }
    wchar_t* endPtr = nullptr;
    double parsed = std::wcstod(text, &endPtr);
    if (endPtr == text || !std::isfinite(parsed)) {
        return false;
    }
    while (*endPtr && std::iswspace(*endPtr)) {
        ++endPtr;
    }
    if (*endPtr != L'\0') {
        return false;
    }
    if (parsed < kMinThreshold - 1e-9 || parsed > kMaxThreshold + 1e-9) {
        return false;
    }
    outValue = ClampAndRoundThreshold(parsed);
    return true;
}

std::wstring FormatThreshold(double value) {
    wchar_t buf[32] = {};
    std::swprintf(buf, ARRAYSIZE(buf), L"%.2f", value);
    return buf;
}

std::wstring GetExeDirectory() {
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        DWORD len = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (len == 0) {
            return L".";
        }
        if (len < path.size() - 1) {
            path.resize(len);
            break;
        }
        path.resize(path.size() * 2);
    }
    size_t pos = path.find_last_of(L"\\/");
    if (pos == std::wstring::npos) {
        return L".";
    }
    return path.substr(0, pos);
}

bool FileExists(const std::wstring& path) {
    DWORD attrs = GetFileAttributesW(path.c_str());
    return (attrs != INVALID_FILE_ATTRIBUTES) && ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0);
}

bool WriteDefaultIniFile(const std::wstring& iniPath, double rtThreshold, double ltThreshold) {
    std::wstring content =
        L"[Trigger]\r\n"
        L"; 取值范围 0.30 ~ 1.00，例如 0.85 表示物理按到 0.85 即线性补满到 1.00\r\n"
        L"rt_threshold=" + FormatThreshold(rtThreshold) + L"\r\n"
        L"lt_threshold=" + FormatThreshold(ltThreshold) + L"\r\n";

    HANDLE hFile = CreateFileW(
        iniPath.c_str(),
        GENERIC_WRITE,
        FILE_SHARE_READ,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    );
    if (hFile == INVALID_HANDLE_VALUE) {
        return false;
    }

    // Write UTF-16 LE BOM so Win32 GetPrivateProfileStringW/WritePrivateProfileStringW
    // and Notepad both preserve Chinese comments cleanly.
    const unsigned char bom[2] = {0xFF, 0xFE};
    DWORD written = 0;
    BOOL ok = WriteFile(hFile, bom, sizeof(bom), &written, nullptr);
    if (ok && !content.empty()) {
        ok = WriteFile(
            hFile,
            content.data(),
            static_cast<DWORD>(content.size() * sizeof(wchar_t)),
            &written,
            nullptr
        );
    }
    CloseHandle(hFile);
    return ok != FALSE;
}

bool SaveIniThresholds(const std::wstring& iniPath, double rtThreshold, double ltThreshold) {
    if (!FileExists(iniPath)) {
        return WriteDefaultIniFile(iniPath, rtThreshold, ltThreshold);
    }
    std::wstring rtStr = FormatThreshold(rtThreshold);
    std::wstring ltStr = FormatThreshold(ltThreshold);
    BOOL okRt = WritePrivateProfileStringW(kIniSection, kIniKeyRt, rtStr.c_str(), iniPath.c_str());
    BOOL okLt = WritePrivateProfileStringW(kIniSection, kIniKeyLt, ltStr.c_str(), iniPath.c_str());
    return (okRt != FALSE) && (okLt != FALSE);
}

void LoadOrCreateIni(const std::wstring& iniPath, double& rtThreshold, double& ltThreshold) {
    if (!FileExists(iniPath)) {
        rtThreshold = kDefaultRtThreshold;
        ltThreshold = kDefaultLtThreshold;
        WriteDefaultIniFile(iniPath, rtThreshold, ltThreshold);
        return;
    }

    wchar_t buf[64] = {};
    double parsed = 0.0;

    if (GetPrivateProfileStringW(kIniSection, kIniKeyRt, L"", buf, ARRAYSIZE(buf), iniPath.c_str()) > 0 &&
        ParseThresholdStrict(buf, parsed)) {
        rtThreshold = parsed;
    } else {
        rtThreshold = kDefaultRtThreshold;
    }

    if (GetPrivateProfileStringW(kIniSection, kIniKeyLt, L"", buf, ARRAYSIZE(buf), iniPath.c_str()) > 0 &&
        ParseThresholdStrict(buf, parsed)) {
        ltThreshold = parsed;
    } else {
        ltThreshold = kDefaultLtThreshold;
    }
}

// -----------------------------------------------------------------------------
// Global Application State
// -----------------------------------------------------------------------------
enum class WorkerState : int {
    WaitingController = 0,
    Connected = 1,
    BusUnavailable = 2,
};

struct AppContext {
    XInputApi xinput;
    std::wstring iniPath;

    // UI-thread canonical thresholds (protected by configMutex for safety)
    std::mutex configMutex;
    double rtThreshold = kDefaultRtThreshold;
    double ltThreshold = kDefaultLtThreshold;

    // Lock-free atomics consumed by 1000Hz worker & notification callback
    std::atomic<int> rtCeiling{ThresholdToCeiling(kDefaultRtThreshold)};
    std::atomic<int> ltCeiling{ThresholdToCeiling(kDefaultLtThreshold)};
    std::atomic<uint64_t> configGen{1};

    // Lifecycle & status atomics
    std::atomic<bool> running{true};
    std::atomic<int> activePhysSlot{-1};  // Valid only while rumble forwarding is active
    std::atomic<int> displayPhysSlot{-1}; // Physical slot shown in UI
    std::atomic<WorkerState> workerState{WorkerState::WaitingController};

    HANDLE stopEvent = nullptr;
    HWND hwnd = nullptr;
    UINT taskbarCreatedMsg = 0;
    NOTIFYICONDATAW nid = {};
    bool trayAdded = false;
    bool shutdownDone = false;

    std::thread workerThread;
};

AppContext g_app;

void ApplyThresholds(double rtThreshold, double ltThreshold, bool persistToIni) {
    rtThreshold = ClampAndRoundThreshold(rtThreshold);
    ltThreshold = ClampAndRoundThreshold(ltThreshold);

    {
        std::lock_guard<std::mutex> lock(g_app.configMutex);
        g_app.rtThreshold = rtThreshold;
        g_app.ltThreshold = ltThreshold;
    }

    g_app.rtCeiling.store(ThresholdToCeiling(rtThreshold), std::memory_order_relaxed);
    g_app.ltCeiling.store(ThresholdToCeiling(ltThreshold), std::memory_order_relaxed);
    g_app.configGen.fetch_add(1, std::memory_order_release);

    if (persistToIni) {
        SaveIniThresholds(g_app.iniPath, rtThreshold, ltThreshold);
    }
}

double GetRtThreshold() {
    std::lock_guard<std::mutex> lock(g_app.configMutex);
    return g_app.rtThreshold;
}

double GetLtThreshold() {
    std::lock_guard<std::mutex> lock(g_app.configMutex);
    return g_app.ltThreshold;
}

// -----------------------------------------------------------------------------
// ViGEmBus Vibration Notification Callback (Runs on ViGEmClient background thread)
// -----------------------------------------------------------------------------
VOID CALLBACK OnX360Notification(
    PVIGEM_CLIENT /*client*/,
    PVIGEM_TARGET /*target*/,
    UCHAR largeMotor,
    UCHAR smallMotor,
    UCHAR /*ledNumber*/,
    LPVOID userData
) {
    auto* app = static_cast<AppContext*>(userData);
    if (!app || !app->xinput.setState) {
        return;
    }
    int slot = app->activePhysSlot.load(std::memory_order_acquire);
    if (slot < 0 || slot > 3) {
        return;
    }
    XInputVibration vib = {};
    vib.wLeftMotorSpeed = static_cast<WORD>(static_cast<unsigned int>(largeMotor) * 257u);
    vib.wRightMotorSpeed = static_cast<WORD>(static_cast<unsigned int>(smallMotor) * 257u);
    app->xinput.setState(static_cast<DWORD>(slot), &vib);
}

// -----------------------------------------------------------------------------
// Worker Thread: Slot Lock -> Virtual X360 Attach -> 1000Hz Remap -> Safe Detach
// -----------------------------------------------------------------------------
void NotifyTrayStateChanged() {
    if (g_app.hwnd) {
        PostMessageW(g_app.hwnd, WM_APP_STATE_CHANGED, 0, 0);
    }
}

void SetWorkerStatus(WorkerState state, int slot) {
    WorkerState prevState = g_app.workerState.exchange(state, std::memory_order_relaxed);
    int prevSlot = g_app.displayPhysSlot.exchange(slot, std::memory_order_relaxed);
    if (prevState != state || prevSlot != slot) {
        NotifyTrayStateChanged();
    }
}

bool SleepInterruptible(DWORD ms) {
    if (!g_app.running.load(std::memory_order_acquire)) {
        return false;
    }
    DWORD waitRes = WaitForSingleObject(g_app.stopEvent, ms);
    return (waitRes == WAIT_TIMEOUT) && g_app.running.load(std::memory_order_acquire);
}

void WorkerLoop() {
    PVIGEM_CLIENT client = nullptr;
    PVIGEM_TARGET target = nullptr;
    bool busConnected = false;

    auto releaseBus = [&]() {
        if (busConnected && client) {
            vigem_disconnect(client);
            busConnected = false;
        }
        if (target) {
            vigem_target_free(target);
            target = nullptr;
        }
        if (client) {
            vigem_free(client);
            client = nullptr;
        }
    };

    while (g_app.running.load(std::memory_order_acquire)) {
        // 1. Ensure connection to ViGEmBus driver (without attaching any virtual gamepad yet)
        if (!busConnected) {
            if (!client) {
                client = vigem_alloc();
                if (!client) {
                    SetWorkerStatus(WorkerState::BusUnavailable, -1);
                    if (!SleepInterruptible(1000)) {
                        break;
                    }
                    continue;
                }
            }
            VIGEM_ERROR connErr = vigem_connect(client);
            if (!VIGEM_SUCCESS(connErr)) {
                SetWorkerStatus(WorkerState::BusUnavailable, -1);
                if (!SleepInterruptible(1000)) {
                    break;
                }
                continue;
            }
            busConnected = true;
            SetWorkerStatus(WorkerState::WaitingController, -1);
        }

        // 2. Poll XInput slots 0..3 every 1000ms while no virtual controller exists
        int physSlot = -1;
        XInputState state = {};
        for (DWORD slot = 0; slot < 4; ++slot) {
            if (g_app.xinput.getState(slot, &state) == ERROR_SUCCESS) {
                physSlot = static_cast<int>(slot);
                break;
            }
        }

        if (physSlot < 0) {
            SetWorkerStatus(WorkerState::WaitingController, -1);
            if (!SleepInterruptible(1000)) {
                break;
            }
            continue;
        }

        // 3. Physical controller locked on physSlot -> attach virtual Xbox 360 controller
        if (!target) {
            target = vigem_target_x360_alloc();
            if (!target) {
                if (!SleepInterruptible(1000)) {
                    break;
                }
                continue;
            }
        }

        VIGEM_ERROR addErr = vigem_target_add(client, target);
        if (!VIGEM_SUCCESS(addErr)) {
            releaseBus();
            SetWorkerStatus(WorkerState::BusUnavailable, -1);
            if (!SleepInterruptible(1000)) {
                break;
            }
            continue;
        }

        g_app.activePhysSlot.store(physSlot, std::memory_order_release);
        vigem_target_x360_register_notification(client, target, OnX360Notification, &g_app);
        SetWorkerStatus(WorkerState::Connected, physSlot);

        // Submit initial state immediately
        auto submitState = [&](const XInputGamepad& gp) {
            XUSB_REPORT report = {};
            report.wButtons = gp.wButtons;
            report.bLeftTrigger = ScaleTrigger(
                gp.bLeftTrigger, g_app.ltCeiling.load(std::memory_order_relaxed));
            report.bRightTrigger = ScaleTrigger(
                gp.bRightTrigger, g_app.rtCeiling.load(std::memory_order_relaxed));
            report.sThumbLX = gp.sThumbLX;
            report.sThumbLY = gp.sThumbLY;
            report.sThumbRX = gp.sThumbRX;
            report.sThumbRY = gp.sThumbRY;
            vigem_target_x360_update(client, target, report);
        };

        uint64_t lastCfgGen = g_app.configGen.load(std::memory_order_acquire);
        DWORD lastPacket = state.dwPacketNumber;
        submitState(state.Gamepad);

        // 4. High-precision 1000Hz polling during active physical connection
        MMRESULT timerRes = timeBeginPeriod(1);

        while (g_app.running.load(std::memory_order_acquire)) {
            if (WaitForSingleObject(g_app.stopEvent, 1) == WAIT_OBJECT_0) {
                break;
            }
            if (!g_app.running.load(std::memory_order_acquire)) {
                break;
            }

            DWORD getRes = g_app.xinput.getState(static_cast<DWORD>(physSlot), &state);
            if (getRes != ERROR_SUCCESS) {
                break;
            }

            uint64_t cfgGen = g_app.configGen.load(std::memory_order_acquire);
            if (state.dwPacketNumber != lastPacket || cfgGen != lastCfgGen) {
                submitState(state.Gamepad);
                lastPacket = state.dwPacketNumber;
                lastCfgGen = cfgGen;
            }
        }

        // 5. Disconnect or shutdown: restore timer, stop rumble, detach virtual controller
        g_app.activePhysSlot.store(-1, std::memory_order_release);

        if (timerRes == TIMERR_NOERROR) {
            timeEndPeriod(1);
        }

        XInputVibration zeroVib = {0, 0};
        g_app.xinput.setState(static_cast<DWORD>(physSlot), &zeroVib);

        vigem_target_x360_unregister_notification(target);
        vigem_target_remove(client, target);
        SetWorkerStatus(WorkerState::WaitingController, -1);

        // Wait 1000ms before re-scanning so Windows PnP fully removes the virtual slot
        if (!SleepInterruptible(1000)) {
            break;
        }
    }

    releaseBus();
}

// -----------------------------------------------------------------------------
// System Tray Icon & Context Menu
// -----------------------------------------------------------------------------
void UpdateTrayTooltip() {
    if (!g_app.trayAdded) {
        return;
    }

    double rt = GetRtThreshold();
    int rtCeil = g_app.rtCeiling.load(std::memory_order_relaxed);
    WorkerState state = g_app.workerState.load(std::memory_order_relaxed);
    int slot = g_app.displayPhysSlot.load(std::memory_order_relaxed);

    wchar_t tip[128] = {};
    if (state == WorkerState::Connected && slot >= 0) {
        std::swprintf(
            tip, ARRAYSIZE(tip),
            L"RT Fixer: 槽位 #%d | RT=%.2f (%d->255)",
            slot, rt, rtCeil
        );
    } else if (state == WorkerState::BusUnavailable) {
        std::swprintf(
            tip, ARRAYSIZE(tip),
            L"RT Fixer: 未检测到 ViGEmBus | RT=%.2f (%d->255)",
            rt, rtCeil
        );
    } else {
        std::swprintf(
            tip, ARRAYSIZE(tip),
            L"RT Fixer: 等待手柄连接 | RT=%.2f (%d->255)",
            rt, rtCeil
        );
    }

    g_app.nid.uFlags = NIF_TIP;
    std::wcsncpy(g_app.nid.szTip, tip, ARRAYSIZE(g_app.nid.szTip) - 1);
    g_app.nid.szTip[ARRAYSIZE(g_app.nid.szTip) - 1] = L'\0';
    Shell_NotifyIconW(NIM_MODIFY, &g_app.nid);
}

void RegisterTrayIcon(HWND hwnd) {
    g_app.nid = {};
    g_app.nid.cbSize = sizeof(g_app.nid);
    g_app.nid.hWnd = hwnd;
    g_app.nid.uID = kTrayIconId;
    g_app.nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    g_app.nid.uCallbackMessage = WM_APP_TRAY;
    g_app.nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    std::wcsncpy(g_app.nid.szTip, L"RT Fixer", ARRAYSIZE(g_app.nid.szTip) - 1);

    if (Shell_NotifyIconW(NIM_ADD, &g_app.nid)) {
        g_app.trayAdded = true;
        UpdateTrayTooltip();
    }
}

void RemoveTrayIcon() {
    if (g_app.trayAdded) {
        Shell_NotifyIconW(NIM_DELETE, &g_app.nid);
        g_app.trayAdded = false;
    }
}

void ShowTrayMenu(HWND hwnd) {
    HMENU hMenu = CreatePopupMenu();
    if (!hMenu) {
        return;
    }

    double rt = GetRtThreshold();
    int rtCenti = static_cast<int>(std::lround(rt * 100.0));
    WorkerState state = g_app.workerState.load(std::memory_order_relaxed);
    int slot = g_app.displayPhysSlot.load(std::memory_order_relaxed);

    wchar_t statusText[128] = {};
    if (state == WorkerState::Connected && slot >= 0) {
        std::swprintf(
            statusText, ARRAYSIZE(statusText),
            L"状态: 已接管槽位 #%d | 当前 RT 阈值: %.2f",
            slot, rt
        );
    } else if (state == WorkerState::BusUnavailable) {
        std::swprintf(
            statusText, ARRAYSIZE(statusText),
            L"状态: 未检测到 ViGEmBus 驱动 | 当前 RT 阈值: %.2f",
            rt
        );
    } else {
        std::swprintf(
            statusText, ARRAYSIZE(statusText),
            L"状态: 等待手柄连接 | 当前 RT 阈值: %.2f",
            rt
        );
    }

    AppendMenuW(hMenu, MF_STRING | MF_GRAYED | MF_DISABLED, IDM_STATUS, statusText);

    HMENU hSubMenu = CreatePopupMenu();
    if (hSubMenu) {
        for (size_t i = 0; i < ARRAYSIZE(kRtPresets); ++i) {
            int presetCenti = static_cast<int>(std::lround(kRtPresets[i].value * 100.0));
            UINT flags = MF_STRING | ((presetCenti == rtCenti) ? MF_CHECKED : MF_UNCHECKED);
            AppendMenuW(hSubMenu, flags, IDM_PRESET_BASE + static_cast<UINT>(i), kRtPresets[i].label);
        }
        AppendMenuW(hSubMenu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(hSubMenu, MF_STRING, IDM_NUDGE_PLUS, L"微调 +0.01");
        AppendMenuW(hSubMenu, MF_STRING, IDM_NUDGE_MINUS, L"微调 -0.01");

        AppendMenuW(hMenu, MF_POPUP, reinterpret_cast<UINT_PTR>(hSubMenu), L"RT 满行程阈值");
    }

    AppendMenuW(hMenu, MF_STRING, IDM_EDIT_INI, L"编辑配置文件 (rt_fixer.ini)");
    AppendMenuW(hMenu, MF_STRING, IDM_RELOAD_INI, L"重新加载配置文件");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(hMenu, MF_STRING, IDM_EXIT, L"退出 (Exit)");

    POINT pt = {};
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    TrackPopupMenu(hMenu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN | TPM_LEFTALIGN, pt.x, pt.y, 0, hwnd, nullptr);
    PostMessageW(hwnd, WM_NULL, 0, 0);

    DestroyMenu(hMenu);
}

void ShutdownCleanly() {
    if (g_app.shutdownDone) {
        return;
    }
    g_app.shutdownDone = true;

    g_app.running.store(false, std::memory_order_release);
    if (g_app.stopEvent) {
        SetEvent(g_app.stopEvent);
    }
    if (g_app.workerThread.joinable()) {
        g_app.workerThread.join();
    }
    RemoveTrayIcon();
}

void HandleMenuCommand(HWND hwnd, UINT cmdId) {
    if (cmdId >= IDM_PRESET_BASE && cmdId < IDM_PRESET_BASE + ARRAYSIZE(kRtPresets)) {
        size_t idx = cmdId - IDM_PRESET_BASE;
        ApplyThresholds(kRtPresets[idx].value, GetLtThreshold(), true);
        UpdateTrayTooltip();
        return;
    }

    switch (cmdId) {
        case IDM_NUDGE_PLUS: {
            double nextRt = ClampAndRoundThreshold(GetRtThreshold() + 0.01);
            ApplyThresholds(nextRt, GetLtThreshold(), true);
            UpdateTrayTooltip();
            break;
        }
        case IDM_NUDGE_MINUS: {
            double nextRt = ClampAndRoundThreshold(GetRtThreshold() - 0.01);
            ApplyThresholds(nextRt, GetLtThreshold(), true);
            UpdateTrayTooltip();
            break;
        }
        case IDM_EDIT_INI: {
            if (!FileExists(g_app.iniPath)) {
                WriteDefaultIniFile(g_app.iniPath, GetRtThreshold(), GetLtThreshold());
            }
            std::wstring quotedPath = L"\"" + g_app.iniPath + L"\"";
            ShellExecuteW(nullptr, L"open", L"notepad.exe", quotedPath.c_str(), nullptr, SW_SHOWNORMAL);
            break;
        }
        case IDM_RELOAD_INI: {
            double rt = kDefaultRtThreshold;
            double lt = kDefaultLtThreshold;
            LoadOrCreateIni(g_app.iniPath, rt, lt);
            ApplyThresholds(rt, lt, false);
            UpdateTrayTooltip();
            break;
        }
        case IDM_EXIT: {
            ShutdownCleanly();
            DestroyWindow(hwnd);
            break;
        }
        default:
            break;
    }
}

LRESULT CALLBACK TrayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (g_app.taskbarCreatedMsg != 0 && msg == g_app.taskbarCreatedMsg) {
        RegisterTrayIcon(hwnd);
        return 0;
    }

    switch (msg) {
        case WM_APP_TRAY:
            if (LOWORD(lParam) == WM_RBUTTONUP || LOWORD(lParam) == WM_CONTEXTMENU) {
                ShowTrayMenu(hwnd);
            }
            return 0;

        case WM_APP_STATE_CHANGED:
            UpdateTrayTooltip();
            return 0;

        case WM_COMMAND:
            HandleMenuCommand(hwnd, LOWORD(wParam));
            return 0;

        case WM_QUERYENDSESSION:
            return TRUE;

        case WM_ENDSESSION:
            if (wParam != FALSE) {
                ShutdownCleanly();
            }
            return 0;

        case WM_CLOSE:
            ShutdownCleanly();
            DestroyWindow(hwnd);
            return 0;

        case WM_DESTROY:
            ShutdownCleanly();
            PostQuitMessage(0);
            return 0;

        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

// -----------------------------------------------------------------------------
// Command-Line Parsing (--rt <0.30-1.00> and --lt <0.30-1.00>)
// -----------------------------------------------------------------------------
bool ApplyCommandLineOverrides(double& rtThreshold, double& ltThreshold) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) {
        return false;
    }

    bool modified = false;
    for (int i = 1; i < argc; ++i) {
        std::wstring arg = argv[i];
        double parsed = 0.0;

        if (_wcsicmp(arg.c_str(), L"--rt") == 0 && i + 1 < argc) {
            if (ParseThresholdStrict(argv[++i], parsed)) {
                rtThreshold = parsed;
                modified = true;
            }
        } else if (_wcsnicmp(arg.c_str(), L"--rt=", 5) == 0) {
            if (ParseThresholdStrict(arg.c_str() + 5, parsed)) {
                rtThreshold = parsed;
                modified = true;
            }
        } else if (_wcsicmp(arg.c_str(), L"--lt") == 0 && i + 1 < argc) {
            if (ParseThresholdStrict(argv[++i], parsed)) {
                ltThreshold = parsed;
                modified = true;
            }
        } else if (_wcsnicmp(arg.c_str(), L"--lt=", 5) == 0) {
            if (ParseThresholdStrict(arg.c_str() + 5, parsed)) {
                ltThreshold = parsed;
                modified = true;
            }
        }
    }

    LocalFree(argv);
    return modified;
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE /*hPrevInstance*/, PWSTR /*pCmdLine*/, int /*nCmdShow*/) {
    // 1. Single-instance guard
    HANDLE hMutex = CreateMutexW(nullptr, FALSE, kMutexName);
    if (!hMutex) {
        return 1;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(hMutex);
        return 0;
    }

    // 2. Dynamically load XInput (xinput1_4.dll -> xinput1_3.dll -> xinput9_1_0.dll)
    if (!g_app.xinput.Load()) {
        CloseHandle(hMutex);
        return 1;
    }

    // 3. Resolve rt_fixer.ini path next to rt_fixer.exe and load/create config
    g_app.iniPath = GetExeDirectory() + L"\\" + kIniFileName;

    double rt = kDefaultRtThreshold;
    double lt = kDefaultLtThreshold;
    LoadOrCreateIni(g_app.iniPath, rt, lt);

    bool cliOverrode = ApplyCommandLineOverrides(rt, lt);
    ApplyThresholds(rt, lt, cliOverrode);

    // 4. Create hidden top-level message window (supports WM_ENDSESSION and TaskbarCreated)
    g_app.taskbarCreatedMsg = RegisterWindowMessageW(L"TaskbarCreated");

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = TrayWndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = kWindowClassName;
    if (!RegisterClassExW(&wc)) {
        g_app.xinput.Unload();
        CloseHandle(hMutex);
        return 1;
    }

    HWND hwnd = CreateWindowExW(
        0,
        kWindowClassName,
        L"RT Fixer",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT,
        CW_USEDEFAULT, CW_USEDEFAULT,
        nullptr,
        nullptr,
        hInstance,
        nullptr
    );
    if (!hwnd) {
        g_app.xinput.Unload();
        CloseHandle(hMutex);
        return 1;
    }
    g_app.hwnd = hwnd;

    g_app.stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_app.stopEvent) {
        DestroyWindow(hwnd);
        g_app.xinput.Unload();
        CloseHandle(hMutex);
        return 1;
    }

    // 5. Register tray icon and launch background polling worker thread
    RegisterTrayIcon(hwnd);
    g_app.workerThread = std::thread(WorkerLoop);

    // 6. Standard Win32 message pump
    MSG msg = {};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    // 7. Final cleanup
    ShutdownCleanly();
    CloseHandle(g_app.stopEvent);
    g_app.stopEvent = nullptr;
    g_app.xinput.Unload();
    CloseHandle(hMutex);
    return static_cast<int>(msg.wParam);
}
