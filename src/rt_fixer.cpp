#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#include <windows.h>
#include <dbt.h>
#include <mmsystem.h>
#include <shellapi.h>

#include "ViGEm/Client.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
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
constexpr wchar_t kLogFileName[] = L"rt_fixer.log";
constexpr wchar_t kLogOldFileName[] = L"rt_fixer.log.old";

constexpr wchar_t kIniSectionTrigger[] = L"Trigger";
constexpr wchar_t kIniKeyRt[] = L"rt_threshold";
constexpr wchar_t kIniKeyLt[] = L"lt_threshold";

constexpr wchar_t kIniSectionAdvanced[] = L"Advanced";
constexpr wchar_t kIniKeyPollMs[] = L"poll_interval_ms";
constexpr wchar_t kIniKeyRumbleEnabled[] = L"rumble_enabled";
constexpr wchar_t kIniKeyRumbleIntervalMs[] = L"rumble_min_interval_ms";
constexpr wchar_t kIniKeyLogEnabled[] = L"log_enabled";

constexpr double kMinThreshold = 0.30;
constexpr double kMaxThreshold = 1.00;
constexpr double kDefaultRtThreshold = 0.85;
constexpr double kDefaultLtThreshold = 1.00;

constexpr int kMinPollMs = 1;
constexpr int kMaxPollMs = 16;
constexpr int kDefaultPollMs = 4;

constexpr int kMinRumbleIntervalMs = 0;
constexpr int kMaxRumbleIntervalMs = 200;
constexpr int kDefaultRumbleIntervalMs = 30;
constexpr DWORD kStopRumbleMaxDelayMs = 10;

constexpr ULONGLONG kSlowCallThresholdMs = 50;
constexpr ULONGLONG kSlowLogCooldownMs = 2000;
constexpr ULONGLONG kDeviceChangeLogCooldownMs = 2000;
constexpr ULONGLONG kOtherSlotProbeIntervalMs = 50;
constexpr ULONGLONG kSlotSwitchQuietMs = 200;
constexpr ULONGLONG kRumbleStatsIntervalMs = 60000;
constexpr ULONGLONG kMaxLogFileBytes = 1024ULL * 1024ULL;
constexpr DWORD kShutdownRumbleWaitMs = 1500;
constexpr DWORD kVirtSlotWaitMaxMs = 4000;

constexpr UINT kTrayIconId = 1;
constexpr UINT WM_APP_TRAY = WM_APP + 1;
constexpr UINT WM_APP_STATE_CHANGED = WM_APP + 2;

enum MenuCommandId : UINT {
    IDM_STATUS = 1000,
    IDM_PRESET_BASE = 1100,
    IDM_NUDGE_PLUS = 1201,
    IDM_NUDGE_MINUS = 1202,
    IDM_TOGGLE_RUMBLE = 1251,
    IDM_RESET_CONN = 1252,
    IDM_EDIT_INI = 1301,
    IDM_VIEW_LOG = 1302,
    IDM_RELOAD_INI = 1303,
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
    const char* loadedDllName = "";

    bool Load() {
        struct DllEntry {
            const wchar_t* wide;
            const char* narrow;
        };
        static const DllEntry kDllNames[] = {
            {L"xinput1_4.dll", "xinput1_4.dll"},
            {L"xinput1_3.dll", "xinput1_3.dll"},
            {L"xinput9_1_0.dll", "xinput9_1_0.dll"},
        };
        for (const DllEntry& dll : kDllNames) {
            HMODULE mod = LoadLibraryW(dll.wide);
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
                loadedDllName = dll.narrow;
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
        loadedDllName = "";
    }
};

// -----------------------------------------------------------------------------
// Config Struct & Helpers
// -----------------------------------------------------------------------------
struct AppConfig {
    double rtThreshold = kDefaultRtThreshold;
    double ltThreshold = kDefaultLtThreshold;
    int pollIntervalMs = kDefaultPollMs;
    bool rumbleEnabled = true;
    int rumbleMinIntervalMs = kDefaultRumbleIntervalMs;
    bool logEnabled = true;
};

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

bool ParseIntStrict(const wchar_t* text, int& outValue) {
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
    long parsed = std::wcstol(text, &endPtr, 10);
    if (endPtr == text) {
        return false;
    }
    while (*endPtr && std::iswspace(*endPtr)) {
        ++endPtr;
    }
    if (*endPtr != L'\0') {
        return false;
    }
    outValue = static_cast<int>(parsed);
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

bool WriteDefaultIniFile(const std::wstring& iniPath, const AppConfig& cfg) {
    std::wstring content =
        L"[Trigger]\r\n"
        L"; 取值范围 0.30 ~ 1.00，例如 0.85 表示物理按到 0.85 即线性补满到 1.00\r\n"
        L"rt_threshold=" + FormatThreshold(cfg.rtThreshold) + L"\r\n"
        L"lt_threshold=" + FormatThreshold(cfg.ltThreshold) + L"\r\n"
        L"\r\n"
        L"[Advanced]\r\n"
        L"; 轮询间隔 (ms)，范围 1 ~ 16。经典蓝牙 Xbox 1708 原生约 125Hz (8ms)，默认 4ms (250Hz) 更稳；有线可设 1\r\n"
        L"poll_interval_ms=" + std::to_wstring(cfg.pollIntervalMs) + L"\r\n"
        L"; 是否开启震动透传 (1=开启, 0=关闭，排查断连时可临时关闭)\r\n"
        L"rumble_enabled=" + std::wstring(cfg.rumbleEnabled ? L"1" : L"0") + L"\r\n"
        L"; 震动发送最小间隔 (ms)，范围 0 ~ 200。默认 30ms，避免高频震动把 Xbox 1708 蓝牙打死\r\n"
        L"rumble_min_interval_ms=" + std::to_wstring(cfg.rumbleMinIntervalMs) + L"\r\n"
        L"; 是否记录诊断日志到同目录 rt_fixer.log (1=开启, 0=关闭，上限 1MB 自动轮转)\r\n"
        L"log_enabled=" + std::wstring(cfg.logEnabled ? L"1" : L"0") + L"\r\n";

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

bool SaveIniThresholds(const std::wstring& iniPath, const AppConfig& cfg) {
    if (!FileExists(iniPath)) {
        return WriteDefaultIniFile(iniPath, cfg);
    }
    std::wstring rtStr = FormatThreshold(cfg.rtThreshold);
    std::wstring ltStr = FormatThreshold(cfg.ltThreshold);
    BOOL okRt = WritePrivateProfileStringW(kIniSectionTrigger, kIniKeyRt, rtStr.c_str(), iniPath.c_str());
    BOOL okLt = WritePrivateProfileStringW(kIniSectionTrigger, kIniKeyLt, ltStr.c_str(), iniPath.c_str());
    return (okRt != FALSE) && (okLt != FALSE);
}

bool SaveIniRumbleEnabled(const std::wstring& iniPath, const AppConfig& cfg) {
    if (!FileExists(iniPath)) {
        return WriteDefaultIniFile(iniPath, cfg);
    }
    return WritePrivateProfileStringW(
               kIniSectionAdvanced,
               kIniKeyRumbleEnabled,
               cfg.rumbleEnabled ? L"1" : L"0",
               iniPath.c_str()) != FALSE;
}

void LoadOrCreateIni(const std::wstring& iniPath, AppConfig& cfg) {
    cfg = AppConfig{};
    if (!FileExists(iniPath)) {
        WriteDefaultIniFile(iniPath, cfg);
        return;
    }

    wchar_t buf[64] = {};
    double parsedDouble = 0.0;
    int parsedInt = 0;

    if (GetPrivateProfileStringW(kIniSectionTrigger, kIniKeyRt, L"", buf, ARRAYSIZE(buf), iniPath.c_str()) > 0 &&
        ParseThresholdStrict(buf, parsedDouble)) {
        cfg.rtThreshold = parsedDouble;
    }
    if (GetPrivateProfileStringW(kIniSectionTrigger, kIniKeyLt, L"", buf, ARRAYSIZE(buf), iniPath.c_str()) > 0 &&
        ParseThresholdStrict(buf, parsedDouble)) {
        cfg.ltThreshold = parsedDouble;
    }
    if (GetPrivateProfileStringW(kIniSectionAdvanced, kIniKeyPollMs, L"", buf, ARRAYSIZE(buf), iniPath.c_str()) > 0 &&
        ParseIntStrict(buf, parsedInt)) {
        cfg.pollIntervalMs = std::clamp(parsedInt, kMinPollMs, kMaxPollMs);
    }
    if (GetPrivateProfileStringW(kIniSectionAdvanced, kIniKeyRumbleEnabled, L"", buf, ARRAYSIZE(buf), iniPath.c_str()) > 0 &&
        ParseIntStrict(buf, parsedInt)) {
        cfg.rumbleEnabled = (parsedInt != 0);
    }
    if (GetPrivateProfileStringW(kIniSectionAdvanced, kIniKeyRumbleIntervalMs, L"", buf, ARRAYSIZE(buf), iniPath.c_str()) > 0 &&
        ParseIntStrict(buf, parsedInt)) {
        cfg.rumbleMinIntervalMs = std::clamp(parsedInt, kMinRumbleIntervalMs, kMaxRumbleIntervalMs);
    }
    if (GetPrivateProfileStringW(kIniSectionAdvanced, kIniKeyLogEnabled, L"", buf, ARRAYSIZE(buf), iniPath.c_str()) > 0 &&
        ParseIntStrict(buf, parsedInt)) {
        cfg.logEnabled = (parsedInt != 0);
    }
}

// -----------------------------------------------------------------------------
// Asynchronous Rumble Controller (Deduplication + Throttling + Stop Priority)
// -----------------------------------------------------------------------------
struct RumbleStats {
    std::atomic<uint64_t> received{0};
    std::atomic<uint64_t> sent{0};
    std::atomic<uint64_t> coalesced{0};
    std::atomic<uint64_t> deduped{0};
    std::atomic<uint64_t> errors{0};
    std::atomic<uint64_t> maxCallMs{0};

    void Reset() {
        received.store(0, std::memory_order_relaxed);
        sent.store(0, std::memory_order_relaxed);
        coalesced.store(0, std::memory_order_relaxed);
        deduped.store(0, std::memory_order_relaxed);
        errors.store(0, std::memory_order_relaxed);
        maxCallMs.store(0, std::memory_order_relaxed);
    }

    void RecordMaxMs(uint64_t ms) {
        uint64_t cur = maxCallMs.load(std::memory_order_relaxed);
        while (ms > cur && !maxCallMs.compare_exchange_weak(cur, ms, std::memory_order_relaxed)) {
        }
    }
};

struct RumbleController {
    std::mutex mtx;
    HANDLE wakeEvent = nullptr;
    uintptr_t activeSession = 0;
    int activeSlot = -1;
    bool hasPending = false;
    uint16_t pendingPacked = 0;
    bool hasLastSent = false;
    uint16_t lastSentPacked = 0;
    ULONGLONG lastSendTick = 0;
    int pendingShutdownStopSlot = -1;
    RumbleStats stats;

    void BeginSession(uintptr_t sessionId, int slot) {
        std::lock_guard<std::mutex> lock(mtx);
        activeSession = sessionId;
        activeSlot = slot;
        hasPending = false;
        pendingPacked = 0;
        hasLastSent = false;
        lastSentPacked = 0;
        lastSendTick = 0;
        pendingShutdownStopSlot = -1;
        stats.Reset();
    }

    void UpdateSlot(int newSlot) {
        std::lock_guard<std::mutex> lock(mtx);
        if (activeSession == 0) {
            return;
        }
        activeSlot = newSlot;
        hasLastSent = false;
        lastSentPacked = 0;
        if (wakeEvent) {
            SetEvent(wakeEvent);
        }
    }

    void RequestFinalStop(bool onlyIfVibrating) {
        std::lock_guard<std::mutex> lock(mtx);
        if (activeSession == 0 || activeSlot < 0) {
            return;
        }
        if (onlyIfVibrating && (!hasLastSent || lastSentPacked == 0)) {
            return;
        }
        pendingShutdownStopSlot = activeSlot;
        pendingPacked = 0;
        hasPending = true;
        if (wakeEvent) {
            SetEvent(wakeEvent);
        }
    }

    void EndSession() {
        std::lock_guard<std::mutex> lock(mtx);
        activeSession = 0;
        activeSlot = -1;
        hasPending = false;
        pendingPacked = 0;
        if (wakeEvent) {
            SetEvent(wakeEvent);
        }
    }

    void Enqueue(uintptr_t sessionId, UCHAR largeMotor, UCHAR smallMotor, bool forceStop = false) {
        uint16_t packed = static_cast<uint16_t>((static_cast<uint16_t>(largeMotor) << 8) | smallMotor);
        std::lock_guard<std::mutex> lock(mtx);
        if (activeSession == 0 || activeSlot < 0) {
            return;
        }
        if (sessionId != 0 && activeSession != sessionId) {
            return;
        }
        if (!forceStop) {
            stats.received.fetch_add(1, std::memory_order_relaxed);
            if (!hasPending && hasLastSent && lastSentPacked == packed) {
                stats.deduped.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            if (hasPending && pendingPacked == packed) {
                stats.deduped.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            if (hasPending) {
                stats.coalesced.fetch_add(1, std::memory_order_relaxed);
            }
        }
        pendingPacked = packed;
        hasPending = true;
        if (wakeEvent) {
            SetEvent(wakeEvent);
        }
    }
};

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
    std::wstring logPath;
    std::wstring logOldPath;

    std::mutex logMutex;
    std::atomic<bool> logEnabled{true};

    std::mutex configMutex;
    AppConfig config;

    // Lock-free atomics consumed by worker & rumble threads
    std::atomic<int> rtCeiling{ThresholdToCeiling(kDefaultRtThreshold)};
    std::atomic<int> ltCeiling{ThresholdToCeiling(kDefaultLtThreshold)};
    std::atomic<int> pollIntervalMs{kDefaultPollMs};
    std::atomic<bool> rumbleEnabled{true};
    std::atomic<int> rumbleMinIntervalMs{kDefaultRumbleIntervalMs};
    std::atomic<uint64_t> configGen{1};

    // Lifecycle & status atomics
    std::atomic<bool> running{true};
    std::atomic<uintptr_t> nextSessionId{1};
    std::atomic<int> displayPhysSlot{-1};
    std::atomic<int> displayVirtSlot{-1};
    std::atomic<WorkerState> workerState{WorkerState::WaitingController};

    // Slow-call & device-change log cooldowns (ms from GetTickCount64)
    std::atomic<ULONGLONG> lastSlowGetLogTick{0};
    std::atomic<ULONGLONG> lastSlowSetLogTick{0};
    std::atomic<ULONGLONG> lastSlowUpdLogTick{0};
    std::atomic<ULONGLONG> lastDeviceChangeLogTick{0};
    std::atomic<bool> deviceChangePending{false};

    RumbleController rumble;
    HANDLE stopEvent = nullptr;
    HANDLE resetEvent = nullptr;
    HANDLE rumbleThreadHandle = nullptr;
    bool rumbleThreadTimedOut = false;

    HWND hwnd = nullptr;
    UINT taskbarCreatedMsg = 0;
    NOTIFYICONDATAW nid = {};
    bool trayAdded = false;
    bool shutdownDone = false;

    std::thread workerThread;
};

AppContext g_app;

// -----------------------------------------------------------------------------
// Lightweight UTF-8 File Logger (1 MB rotation, throttled hot-path warnings)
// -----------------------------------------------------------------------------
void LogLine(const char* level, const char* fmt, ...) {
    if (!g_app.logEnabled.load(std::memory_order_relaxed) || g_app.logPath.empty()) {
        return;
    }

    SYSTEMTIME st = {};
    GetLocalTime(&st);

    char msgBuf[512] = {};
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(msgBuf, sizeof(msgBuf), fmt, args);
    va_end(args);

    char lineBuf[640] = {};
    int len = std::snprintf(
        lineBuf, sizeof(lineBuf),
        "[%04u-%02u-%02u %02u:%02u:%02u.%03u] [%s] %s\r\n",
        st.wYear, st.wMonth, st.wDay,
        st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
        level, msgBuf
    );
    if (len <= 0) {
        return;
    }
    if (static_cast<size_t>(len) >= sizeof(lineBuf)) {
        len = static_cast<int>(sizeof(lineBuf) - 1);
    }

    std::lock_guard<std::mutex> lock(g_app.logMutex);

    WIN32_FILE_ATTRIBUTE_DATA attr = {};
    if (GetFileAttributesExW(g_app.logPath.c_str(), GetFileExInfoStandard, &attr)) {
        ULARGE_INTEGER sz = {};
        sz.LowPart = attr.nFileSizeLow;
        sz.HighPart = attr.nFileSizeHigh;
        if (sz.QuadPart >= kMaxLogFileBytes) {
            MoveFileExW(g_app.logPath.c_str(), g_app.logOldPath.c_str(), MOVEFILE_REPLACE_EXISTING);
        }
    }

    HANDLE hFile = CreateFileW(
        g_app.logPath.c_str(),
        FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    );
    if (hFile != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(hFile, lineBuf, static_cast<DWORD>(len), &written, nullptr);
        CloseHandle(hFile);
    }
}

bool TryAcquireLogCooldown(std::atomic<ULONGLONG>& lastTick, ULONGLONG now, ULONGLONG cooldownMs) {
    ULONGLONG prev = lastTick.load(std::memory_order_relaxed);
    if (prev != 0 && now >= prev && (now - prev) < cooldownMs) {
        return false;
    }
    return lastTick.compare_exchange_strong(prev, now, std::memory_order_relaxed);
}

void LogRumbleStats(const char* tag) {
    const auto& s = g_app.rumble.stats;
    uint64_t recv = s.received.load(std::memory_order_relaxed);
    uint64_t sent = s.sent.load(std::memory_order_relaxed);
    uint64_t coal = s.coalesced.load(std::memory_order_relaxed);
    uint64_t dedup = s.deduped.load(std::memory_order_relaxed);
    uint64_t errs = s.errors.load(std::memory_order_relaxed);
    uint64_t maxMs = s.maxCallMs.load(std::memory_order_relaxed);
    if (recv == 0 && sent == 0 && errs == 0) {
        return;
    }
    LogLine(
        "INFO",
        "Rumble stats (%s): received=%llu sent=%llu coalesced=%llu deduped=%llu errors=%llu max_call_ms=%llu",
        tag,
        static_cast<unsigned long long>(recv),
        static_cast<unsigned long long>(sent),
        static_cast<unsigned long long>(coal),
        static_cast<unsigned long long>(dedup),
        static_cast<unsigned long long>(errs),
        static_cast<unsigned long long>(maxMs)
    );
}

// -----------------------------------------------------------------------------
// Config Accessors
// -----------------------------------------------------------------------------
void ApplyConfig(const AppConfig& newCfg) {
    AppConfig cfg = newCfg;
    cfg.rtThreshold = ClampAndRoundThreshold(cfg.rtThreshold);
    cfg.ltThreshold = ClampAndRoundThreshold(cfg.ltThreshold);
    cfg.pollIntervalMs = std::clamp(cfg.pollIntervalMs, kMinPollMs, kMaxPollMs);
    cfg.rumbleMinIntervalMs = std::clamp(cfg.rumbleMinIntervalMs, kMinRumbleIntervalMs, kMaxRumbleIntervalMs);

    {
        std::lock_guard<std::mutex> lock(g_app.configMutex);
        g_app.config = cfg;
    }

    g_app.rtCeiling.store(ThresholdToCeiling(cfg.rtThreshold), std::memory_order_relaxed);
    g_app.ltCeiling.store(ThresholdToCeiling(cfg.ltThreshold), std::memory_order_relaxed);
    g_app.pollIntervalMs.store(cfg.pollIntervalMs, std::memory_order_relaxed);
    g_app.rumbleEnabled.store(cfg.rumbleEnabled, std::memory_order_relaxed);
    g_app.rumbleMinIntervalMs.store(cfg.rumbleMinIntervalMs, std::memory_order_relaxed);
    g_app.logEnabled.store(cfg.logEnabled, std::memory_order_relaxed);
    g_app.configGen.fetch_add(1, std::memory_order_release);
}

AppConfig GetConfigSnapshot() {
    std::lock_guard<std::mutex> lock(g_app.configMutex);
    return g_app.config;
}

// -----------------------------------------------------------------------------
// ViGEmBus Vibration Notification Callback (Non-blocking!)
// -----------------------------------------------------------------------------
VOID CALLBACK OnX360Notification(
    PVIGEM_CLIENT /*client*/,
    PVIGEM_TARGET /*target*/,
    UCHAR largeMotor,
    UCHAR smallMotor,
    UCHAR /*ledNumber*/,
    LPVOID userData
) {
    if (!g_app.rumbleEnabled.load(std::memory_order_relaxed)) {
        return;
    }
    uintptr_t sessionId = reinterpret_cast<uintptr_t>(userData);
    g_app.rumble.Enqueue(sessionId, largeMotor, smallMotor, false);
}

DWORD WINAPI RumbleThreadProc(LPVOID /*param*/) {
    HANDLE handles[2] = {g_app.stopEvent, g_app.rumble.wakeEvent};
    DWORD waitMs = INFINITE;

    while (g_app.running.load(std::memory_order_acquire)) {
        DWORD waitRes = WaitForMultipleObjects(2, handles, FALSE, waitMs);
        if (waitRes == WAIT_OBJECT_0 || !g_app.running.load(std::memory_order_acquire)) {
            break;
        }

        int slot = -1;
        uint16_t packed = 0;
        bool shouldSend = false;
        waitMs = INFINITE;

        {
            std::lock_guard<std::mutex> lock(g_app.rumble.mtx);
            if (g_app.rumble.hasPending && g_app.rumble.activeSession != 0 && g_app.rumble.activeSlot >= 0) {
                bool enabled = g_app.rumbleEnabled.load(std::memory_order_relaxed);
                bool isStop = (g_app.rumble.pendingPacked == 0);
                if (!enabled && !isStop) {
                    g_app.rumble.hasPending = false;
                } else {
                    ULONGLONG now = GetTickCount64();
                    ULONGLONG elapsed = (g_app.rumble.lastSendTick == 0 || now < g_app.rumble.lastSendTick)
                                            ? 100000ULL
                                            : (now - g_app.rumble.lastSendTick);
                    DWORD minInterval = static_cast<DWORD>(
                        std::max(0, g_app.rumbleMinIntervalMs.load(std::memory_order_relaxed)));
                    DWORD requiredInterval = isStop ? std::min(minInterval, kStopRumbleMaxDelayMs) : minInterval;

                    if (elapsed < requiredInterval) {
                        waitMs = static_cast<DWORD>(requiredInterval - elapsed);
                    } else {
                        slot = g_app.rumble.activeSlot;
                        packed = g_app.rumble.pendingPacked;
                        g_app.rumble.hasPending = false;
                        g_app.rumble.lastSentPacked = packed;
                        g_app.rumble.hasLastSent = true;
                        g_app.rumble.lastSendTick = now;
                        shouldSend = true;
                    }
                }
            }
        }

        if (shouldSend && g_app.xinput.setState && slot >= 0 && slot <= 3) {
            UCHAR largeMotor = static_cast<UCHAR>((packed >> 8) & 0xFFu);
            UCHAR smallMotor = static_cast<UCHAR>(packed & 0xFFu);
            XInputVibration vib = {};
            vib.wLeftMotorSpeed = static_cast<WORD>(static_cast<unsigned int>(largeMotor) * 257u);
            vib.wRightMotorSpeed = static_cast<WORD>(static_cast<unsigned int>(smallMotor) * 257u);

            ULONGLONG t0 = GetTickCount64();
            DWORD err = g_app.xinput.setState(static_cast<DWORD>(slot), &vib);
            ULONGLONG dt = GetTickCount64() - t0;

            g_app.rumble.stats.sent.fetch_add(1, std::memory_order_relaxed);
            g_app.rumble.stats.RecordMaxMs(dt);

            if (err != ERROR_SUCCESS) {
                g_app.rumble.stats.errors.fetch_add(1, std::memory_order_relaxed);
                if (TryAcquireLogCooldown(g_app.lastSlowSetLogTick, t0 + dt, kSlowLogCooldownMs)) {
                    LogLine(
                        "WARN",
                        "XInputSetState(slot=%d, L=%u, R=%u) failed err=%lu (dt=%llums)",
                        slot, static_cast<unsigned>(largeMotor), static_cast<unsigned>(smallMotor),
                        static_cast<unsigned long>(err), static_cast<unsigned long long>(dt)
                    );
                }
            } else if (dt >= kSlowCallThresholdMs) {
                if (TryAcquireLogCooldown(g_app.lastSlowSetLogTick, t0 + dt, kSlowLogCooldownMs)) {
                    LogLine(
                        "WARN",
                        "Slow XInputSetState(slot=%d, L=%u, R=%u): %llums",
                        slot, static_cast<unsigned>(largeMotor), static_cast<unsigned>(smallMotor),
                        static_cast<unsigned long long>(dt)
                    );
                }
            }
        }
    }

    // On exit, flush a single final (0, 0) stop command if requested and not already zeroed.
    int finalStopSlot = -1;
    {
        std::lock_guard<std::mutex> lock(g_app.rumble.mtx);
        if (g_app.rumble.pendingShutdownStopSlot >= 0 &&
            (!g_app.rumble.hasLastSent || g_app.rumble.lastSentPacked != 0)) {
            finalStopSlot = g_app.rumble.pendingShutdownStopSlot;
            g_app.rumble.lastSentPacked = 0;
            g_app.rumble.hasLastSent = true;
        }
    }
    if (finalStopSlot >= 0 && finalStopSlot <= 3 && g_app.xinput.setState) {
        XInputVibration zeroVib = {0, 0};
        g_app.xinput.setState(static_cast<DWORD>(finalStopSlot), &zeroVib);
    }

    return 0;
}

// -----------------------------------------------------------------------------
// Worker Thread: Slot Lock -> Virtual X360 Attach -> Polling -> Safe Recovery
// -----------------------------------------------------------------------------
void NotifyTrayStateChanged() {
    if (g_app.hwnd) {
        PostMessageW(g_app.hwnd, WM_APP_STATE_CHANGED, 0, 0);
    }
}

void SetWorkerStatus(WorkerState state, int physSlot, int virtSlot) {
    WorkerState prevState = g_app.workerState.exchange(state, std::memory_order_relaxed);
    int prevPhys = g_app.displayPhysSlot.exchange(physSlot, std::memory_order_relaxed);
    int prevVirt = g_app.displayVirtSlot.exchange(virtSlot, std::memory_order_relaxed);
    if (prevState != state || prevPhys != physSlot || prevVirt != virtSlot) {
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

bool GamepadMatchesReport(const XInputGamepad& gp, const XUSB_REPORT& rep) {
    return gp.wButtons == rep.wButtons &&
           gp.bLeftTrigger == rep.bLeftTrigger &&
           gp.bRightTrigger == rep.bRightTrigger &&
           gp.sThumbLX == rep.sThumbLX &&
           gp.sThumbLY == rep.sThumbLY &&
           gp.sThumbRX == rep.sThumbRX &&
           gp.sThumbRY == rep.sThumbRY;
}

void LogAllXInputSlots(const char* reason, int curPhysSlot) {
    if (!g_app.logEnabled.load(std::memory_order_relaxed) || !g_app.xinput.getState) {
        return;
    }
    char parts[4][64] = {};
    for (int i = 0; i < 4; ++i) {
        XInputState st = {};
        DWORD res = g_app.xinput.getState(static_cast<DWORD>(i), &st);
        if (res == ERROR_SUCCESS) {
            std::snprintf(
                parts[i], sizeof(parts[i]),
                "[%d:ok pkt=%lu btn=0x%04X rt=%u]",
                i,
                static_cast<unsigned long>(st.dwPacketNumber),
                static_cast<unsigned>(st.Gamepad.wButtons),
                static_cast<unsigned>(st.Gamepad.bRightTrigger)
            );
        } else {
            std::snprintf(parts[i], sizeof(parts[i]), "[%d:err=%lu]", i, static_cast<unsigned long>(res));
        }
    }
    LogLine("INFO", "XInput slots (%s, phys=%d): %s %s %s %s",
            reason, curPhysSlot, parts[0], parts[1], parts[2], parts[3]);
}

void WorkerLoop() {
    PVIGEM_CLIENT client = nullptr;
    PVIGEM_TARGET target = nullptr;
    bool busConnected = false;

    auto releaseBus = [&](bool waitBeforeFreeTarget) {
        if (busConnected && client) {
            vigem_disconnect(client);
            busConnected = false;
        }
        if (waitBeforeFreeTarget && target) {
            SleepInterruptible(300);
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

    bool loggedBusUnavailable = false;

    while (g_app.running.load(std::memory_order_acquire)) {
        // 1. Ensure connection to ViGEmBus driver (without attaching any virtual gamepad yet)
        if (!busConnected) {
            if (!client) {
                client = vigem_alloc();
                if (!client) {
                    SetWorkerStatus(WorkerState::BusUnavailable, -1, -1);
                    if (!loggedBusUnavailable) {
                        LogLine("ERROR", "vigem_alloc() returned nullptr");
                        loggedBusUnavailable = true;
                    }
                    if (!SleepInterruptible(1000)) {
                        break;
                    }
                    continue;
                }
            }
            VIGEM_ERROR connErr = vigem_connect(client);
            if (!VIGEM_SUCCESS(connErr)) {
                SetWorkerStatus(WorkerState::BusUnavailable, -1, -1);
                if (!loggedBusUnavailable) {
                    LogLine("WARN", "vigem_connect() failed: 0x%08X", static_cast<unsigned>(connErr));
                    loggedBusUnavailable = true;
                }
                if (!SleepInterruptible(1000)) {
                    break;
                }
                continue;
            }
            busConnected = true;
            loggedBusUnavailable = false;
            LogLine("INFO", "Connected to ViGEmBus driver");
            SetWorkerStatus(WorkerState::WaitingController, -1, -1);
        }

        // Clear any stale manual-reset request while idle
        ResetEvent(g_app.resetEvent);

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
            SetWorkerStatus(WorkerState::WaitingController, -1, -1);
            if (!SleepInterruptible(1000)) {
                break;
            }
            continue;
        }

        // 3. Physical controller locked on physSlot -> attach virtual Xbox 360 controller
        if (!target) {
            target = vigem_target_x360_alloc();
            if (!target) {
                LogLine("ERROR", "vigem_target_x360_alloc() returned nullptr");
                if (!SleepInterruptible(1000)) {
                    break;
                }
                continue;
            }
        }

        VIGEM_ERROR addErr = vigem_target_add(client, target);
        if (!VIGEM_SUCCESS(addErr)) {
            LogLine("ERROR", "vigem_target_add() failed for phys_slot=%d: 0x%08X",
                    physSlot, static_cast<unsigned>(addErr));
            releaseBus(false);
            SetWorkerStatus(WorkerState::BusUnavailable, -1, -1);
            if (!SleepInterruptible(1000)) {
                break;
            }
            continue;
        }

        int virtSlot = -1;
        ULONG rawVirtIdx = 0;
        if (VIGEM_SUCCESS(vigem_target_x360_get_user_index(client, target, &rawVirtIdx))) {
            virtSlot = static_cast<int>(rawVirtIdx);
        }

        uintptr_t sessionId = g_app.nextSessionId.fetch_add(1, std::memory_order_relaxed);
        if (sessionId == 0) {
            sessionId = g_app.nextSessionId.fetch_add(1, std::memory_order_relaxed);
        }

        g_app.rumble.BeginSession(sessionId, physSlot);
        VIGEM_ERROR regErr = vigem_target_x360_register_notification(
            client, target, OnX360Notification, reinterpret_cast<LPVOID>(sessionId));
        if (!VIGEM_SUCCESS(regErr)) {
            LogLine("WARN", "vigem_target_x360_register_notification() failed: 0x%08X",
                    static_cast<unsigned>(regErr));
        }

        LogLine("INFO", "Session #%llu started: phys_slot=%d virt_slot=%d serial=%lu poll=%dms rumble=%d(%dms)",
                static_cast<unsigned long long>(sessionId),
                physSlot, virtSlot,
                static_cast<unsigned long>(vigem_target_get_index(target)),
                g_app.pollIntervalMs.load(std::memory_order_relaxed),
                g_app.rumbleEnabled.load(std::memory_order_relaxed) ? 1 : 0,
                g_app.rumbleMinIntervalMs.load(std::memory_order_relaxed));

        SetWorkerStatus(WorkerState::Connected, physSlot, virtSlot);

        XUSB_REPORT lastSubmittedReport = {};
        bool hasSubmittedReport = false;
        ULONGLONG lastSubmitTick = 0;

        auto submitState = [&](const XInputGamepad& gp) -> VIGEM_ERROR {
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

            ULONGLONG t0 = GetTickCount64();
            VIGEM_ERROR err = vigem_target_x360_update(client, target, report);
            ULONGLONG dt = GetTickCount64() - t0;
            if (VIGEM_SUCCESS(err)) {
                lastSubmittedReport = report;
                hasSubmittedReport = true;
                lastSubmitTick = t0 + dt;
            }
            if (dt >= kSlowCallThresholdMs &&
                TryAcquireLogCooldown(g_app.lastSlowUpdLogTick, t0 + dt, kSlowLogCooldownMs)) {
                LogLine("WARN", "Slow vigem_target_x360_update(): %llums (err=0x%08X)",
                        static_cast<unsigned long long>(dt), static_cast<unsigned>(err));
            }
            return err;
        };

        uint64_t lastCfgGen = g_app.configGen.load(std::memory_order_acquire);
        DWORD lastPacket = state.dwPacketNumber;
        ULONGLONG lastPhysChangeTick = GetTickCount64();
        VIGEM_ERROR initUpdErr = submitState(state.Gamepad);

        bool otherSlotValid[4] = {};
        DWORD otherSlotPkt[4] = {};
        ULONGLONG lastOtherProbeTick = GetTickCount64();
        g_app.deviceChangePending.store(false, std::memory_order_relaxed);

        bool disconnectedAbnormally = false;
        bool busError = !VIGEM_SUCCESS(initUpdErr);
        bool manualReset = false;
        const char* endReason = busError ? "initial_update_failed" : "shutdown";

        if (busError) {
            LogLine("ERROR", "Initial vigem_target_x360_update() failed: 0x%08X",
                    static_cast<unsigned>(initUpdErr));
        }

        // 4. Polling loop during active physical connection
        MMRESULT timerRes = timeBeginPeriod(1);
        HANDLE waitHandles[2] = {g_app.stopEvent, g_app.resetEvent};
        ULONGLONG lastStatsTick = GetTickCount64();
        int virtIdxRetries = 0;

        while (!busError && g_app.running.load(std::memory_order_acquire)) {
            DWORD pollMs = static_cast<DWORD>(
                std::clamp(g_app.pollIntervalMs.load(std::memory_order_relaxed), kMinPollMs, kMaxPollMs));
            DWORD waitRes = WaitForMultipleObjects(2, waitHandles, FALSE, pollMs);
            if (waitRes == WAIT_OBJECT_0 || !g_app.running.load(std::memory_order_acquire)) {
                endReason = "shutdown";
                break;
            }
            if (waitRes == WAIT_OBJECT_0 + 1) {
                ResetEvent(g_app.resetEvent);
                LogAllXInputSlots("manual_reset", physSlot);
                manualReset = true;
                endReason = "manual_reset";
                break;
            }

            // Retry querying virtual user index briefly if Windows was still assigning it
            if (virtSlot < 0 && virtIdxRetries < 10) {
                ++virtIdxRetries;
                ULONG idx = 0;
                if (VIGEM_SUCCESS(vigem_target_x360_get_user_index(client, target, &idx))) {
                    virtSlot = static_cast<int>(idx);
                    LogLine("INFO", "Virtual Xbox 360 assigned to slot #%d", virtSlot);
                    SetWorkerStatus(WorkerState::Connected, physSlot, virtSlot);
                }
            }

            ULONGLONG t0 = GetTickCount64();
            DWORD getRes = g_app.xinput.getState(static_cast<DWORD>(physSlot), &state);
            ULONGLONG dt = GetTickCount64() - t0;
            if (dt >= kSlowCallThresholdMs &&
                TryAcquireLogCooldown(g_app.lastSlowGetLogTick, t0 + dt, kSlowLogCooldownMs)) {
                LogLine("WARN", "Slow XInputGetState(slot=%d): %llums (res=%lu)",
                        physSlot, static_cast<unsigned long long>(dt),
                        static_cast<unsigned long>(getRes));
            }

            if (getRes != ERROR_SUCCESS) {
                LogLine("WARN", "Physical controller disconnected: slot=%d err=%lu",
                        physSlot, static_cast<unsigned long>(getRes));
                LogAllXInputSlots("physical_disconnect", physSlot);
                disconnectedAbnormally = true;
                endReason = "physical_disconnect";
                break;
            }

            ULONGLONG now = t0 + dt;
            uint64_t cfgGen = g_app.configGen.load(std::memory_order_acquire);
            if (state.dwPacketNumber != lastPacket || cfgGen != lastCfgGen) {
                if (state.dwPacketNumber != lastPacket) {
                    lastPhysChangeTick = now;
                }
                VIGEM_ERROR updErr = submitState(state.Gamepad);
                if (!VIGEM_SUCCESS(updErr)) {
                    LogLine("ERROR", "vigem_target_x360_update() failed: 0x%08X",
                            static_cast<unsigned>(updErr));
                    busError = true;
                    endReason = "vigem_update_failed";
                    break;
                }
                lastPacket = state.dwPacketNumber;
                lastCfgGen = cfgGen;
            }

            if (g_app.deviceChangePending.exchange(false, std::memory_order_acq_rel)) {
                if (TryAcquireLogCooldown(g_app.lastDeviceChangeLogTick, now, kDeviceChangeLogCooldownMs)) {
                    LogAllXInputSlots("device_change", physSlot);
                }
            }

            // Detect XInput slot-shift (e.g. Bluetooth blip causes virtual X360 to slide into
            // physSlot while the reconnected physical controller lands on another slot).
            if (now >= lastOtherProbeTick && (now - lastOtherProbeTick) >= kOtherSlotProbeIntervalMs) {
                lastOtherProbeTick = now;
                bool quietEnough =
                    (now >= lastSubmitTick && (now - lastSubmitTick) >= kSlotSwitchQuietMs) &&
                    (now >= lastPhysChangeTick && (now - lastPhysChangeTick) >= kSlotSwitchQuietMs);

                for (int j = 0; j < 4; ++j) {
                    if (j == physSlot) {
                        continue;
                    }
                    XInputState other = {};
                    if (g_app.xinput.getState(static_cast<DWORD>(j), &other) != ERROR_SUCCESS) {
                        otherSlotValid[j] = false;
                        continue;
                    }
                    if (!otherSlotValid[j]) {
                        otherSlotValid[j] = true;
                        otherSlotPkt[j] = other.dwPacketNumber;
                        continue;
                    }
                    if (other.dwPacketNumber != otherSlotPkt[j]) {
                        otherSlotPkt[j] = other.dwPacketNumber;
                        if (quietEnough &&
                            (!hasSubmittedReport || !GamepadMatchesReport(other.Gamepad, lastSubmittedReport))) {
                            LogAllXInputSlots("before_auto_switch", physSlot);
                            int oldSlot = physSlot;
                            LogLine("WARN",
                                    "Auto slot-shift recovery: phys_slot #%d -> #%d (idle=%llums, new_pkt=%lu)",
                                    oldSlot, j,
                                    static_cast<unsigned long long>(now - lastPhysChangeTick),
                                    static_cast<unsigned long>(other.dwPacketNumber));
                            physSlot = j;
                            lastPacket = other.dwPacketNumber;
                            lastPhysChangeTick = now;
                            otherSlotValid[oldSlot] = false;
                            otherSlotValid[j] = false;
                            g_app.rumble.UpdateSlot(physSlot);
                            SetWorkerStatus(WorkerState::Connected, physSlot, virtSlot);

                            VIGEM_ERROR updErr = submitState(other.Gamepad);
                            if (!VIGEM_SUCCESS(updErr)) {
                                LogLine("ERROR", "vigem_target_x360_update() after slot switch failed: 0x%08X",
                                        static_cast<unsigned>(updErr));
                                busError = true;
                                endReason = "vigem_update_failed";
                            }
                            break;
                        }
                    }
                }
            }

            if (now >= lastStatsTick && (now - lastStatsTick) >= kRumbleStatsIntervalMs) {
                LogRumbleStats("periodic");
                lastStatsTick = now;
            }
        }

        // 5. Disconnect, reset, or shutdown: restore timer, safely stop rumble, detach virtual controller
        if (timerRes == TIMERR_NOERROR) {
            timeEndPeriod(1);
        }

        // Only send stop-rumble when the controller did NOT disconnect abnormally,
        // and send it via the async rumble thread so a wedged Bluetooth stack cannot block cleanup.
        if (!disconnectedAbnormally) {
            g_app.rumble.RequestFinalStop(true);
            SleepInterruptible(30);
        }
        LogRumbleStats("session_end");
        g_app.rumble.EndSession();

        vigem_target_x360_unregister_notification(target);
        VIGEM_ERROR remErr = vigem_target_remove(client, target);
        LogLine("INFO", "Session #%llu ended (reason=%s, remove_err=0x%08X)",
                static_cast<unsigned long long>(sessionId), endReason,
                static_cast<unsigned>(remErr));

        // Rebuild ViGEmBus client & target cleanly on bus error or manual reset
        if (busError || manualReset || !VIGEM_SUCCESS(remErr)) {
            releaseBus(g_app.running.load(std::memory_order_acquire));
        }

        SetWorkerStatus(WorkerState::WaitingController, -1, -1);

        if (!g_app.running.load(std::memory_order_acquire)) {
            break;
        }

        // Wait at least 1000ms, and if we know the virtual slot, confirm Windows PnP removed it
        // before scanning 0..3 again (prevents locking onto our own dying virtual controller).
        ULONGLONG waitStart = GetTickCount64();
        if (!SleepInterruptible(1000)) {
            break;
        }
        if (virtSlot >= 0 && virtSlot <= 3 && virtSlot != physSlot) {
            XInputState probe = {};
            while (g_app.running.load(std::memory_order_acquire) &&
                   g_app.xinput.getState(static_cast<DWORD>(virtSlot), &probe) == ERROR_SUCCESS) {
                ULONGLONG waited = GetTickCount64() - waitStart;
                if (waited >= 1000ULL + kVirtSlotWaitMaxMs) {
                    LogLine("WARN", "Virtual slot #%d still occupied after %llums; resuming scan",
                            virtSlot, static_cast<unsigned long long>(waited));
                    break;
                }
                if (!SleepInterruptible(200)) {
                    break;
                }
            }
        }
    }

    releaseBus(false);
}

// -----------------------------------------------------------------------------
// System Tray Icon & Context Menu
// -----------------------------------------------------------------------------
void UpdateTrayTooltip() {
    if (!g_app.trayAdded) {
        return;
    }

    AppConfig cfg = GetConfigSnapshot();
    int rtCeil = g_app.rtCeiling.load(std::memory_order_relaxed);
    WorkerState state = g_app.workerState.load(std::memory_order_relaxed);
    int physSlot = g_app.displayPhysSlot.load(std::memory_order_relaxed);
    const wchar_t* rumbleSuffix = cfg.rumbleEnabled ? L"" : L" | 震动关";

    wchar_t tip[128] = {};
    if (state == WorkerState::Connected && physSlot >= 0) {
        std::swprintf(
            tip, ARRAYSIZE(tip),
            L"RT Fixer: 槽位 #%d | RT=%.2f (%d->255)%s",
            physSlot, cfg.rtThreshold, rtCeil, rumbleSuffix
        );
    } else if (state == WorkerState::BusUnavailable) {
        std::swprintf(
            tip, ARRAYSIZE(tip),
            L"RT Fixer: 未检测到 ViGEmBus | RT=%.2f (%d->255)%s",
            cfg.rtThreshold, rtCeil, rumbleSuffix
        );
    } else {
        std::swprintf(
            tip, ARRAYSIZE(tip),
            L"RT Fixer: 等待手柄连接 | RT=%.2f (%d->255)%s",
            cfg.rtThreshold, rtCeil, rumbleSuffix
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

    AppConfig cfg = GetConfigSnapshot();
    int rtCenti = static_cast<int>(std::lround(cfg.rtThreshold * 100.0));
    WorkerState state = g_app.workerState.load(std::memory_order_relaxed);
    int physSlot = g_app.displayPhysSlot.load(std::memory_order_relaxed);
    int virtSlot = g_app.displayVirtSlot.load(std::memory_order_relaxed);

    wchar_t statusText[160] = {};
    if (state == WorkerState::Connected && physSlot >= 0) {
        if (virtSlot >= 0) {
            std::swprintf(
                statusText, ARRAYSIZE(statusText),
                L"状态: 已接管槽位 #%d (虚拟 #%d) | RT 阈值: %.2f",
                physSlot, virtSlot, cfg.rtThreshold
            );
        } else {
            std::swprintf(
                statusText, ARRAYSIZE(statusText),
                L"状态: 已接管槽位 #%d | 当前 RT 阈值: %.2f",
                physSlot, cfg.rtThreshold
            );
        }
    } else if (state == WorkerState::BusUnavailable) {
        std::swprintf(
            statusText, ARRAYSIZE(statusText),
            L"状态: 未检测到 ViGEmBus 驱动 | 当前 RT 阈值: %.2f",
            cfg.rtThreshold
        );
    } else {
        std::swprintf(
            statusText, ARRAYSIZE(statusText),
            L"状态: 等待手柄连接 | 当前 RT 阈值: %.2f",
            cfg.rtThreshold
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

    wchar_t rumbleLabel[96] = {};
    if (cfg.rumbleMinIntervalMs > 0) {
        std::swprintf(rumbleLabel, ARRAYSIZE(rumbleLabel), L"震动透传 (已节流 %dms)", cfg.rumbleMinIntervalMs);
    } else {
        std::swprintf(rumbleLabel, ARRAYSIZE(rumbleLabel), L"震动透传 (未节流)");
    }
    AppendMenuW(
        hMenu,
        MF_STRING | (cfg.rumbleEnabled ? MF_CHECKED : MF_UNCHECKED),
        IDM_TOGGLE_RUMBLE,
        rumbleLabel
    );
    AppendMenuW(hMenu, MF_STRING, IDM_RESET_CONN, L"手动重置连接");

    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(hMenu, MF_STRING, IDM_EDIT_INI, L"编辑配置文件 (rt_fixer.ini)");
    AppendMenuW(hMenu, MF_STRING, IDM_VIEW_LOG, L"查看诊断日志 (rt_fixer.log)");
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

void ShutdownCleanly(const char* reason) {
    if (g_app.shutdownDone) {
        return;
    }
    g_app.shutdownDone = true;

    LogLine("INFO", "Shutting down (reason=%s)", reason);
    g_app.rumble.RequestFinalStop(true);
    g_app.running.store(false, std::memory_order_release);
    if (g_app.stopEvent) {
        SetEvent(g_app.stopEvent);
    }
    if (g_app.rumble.wakeEvent) {
        SetEvent(g_app.rumble.wakeEvent);
    }
    if (g_app.workerThread.joinable()) {
        g_app.workerThread.join();
    }
    if (g_app.rumbleThreadHandle) {
        DWORD waitRes = WaitForSingleObject(g_app.rumbleThreadHandle, kShutdownRumbleWaitMs);
        if (waitRes == WAIT_TIMEOUT) {
            g_app.rumbleThreadTimedOut = true;
            LogLine("WARN", "Rumble thread did not exit within %lums (likely blocked in XInputSetState)",
                    static_cast<unsigned long>(kShutdownRumbleWaitMs));
        }
        CloseHandle(g_app.rumbleThreadHandle);
        g_app.rumbleThreadHandle = nullptr;
    }
    RemoveTrayIcon();
}

void HandleMenuCommand(HWND hwnd, UINT cmdId) {
    if (cmdId >= IDM_PRESET_BASE && cmdId < IDM_PRESET_BASE + ARRAYSIZE(kRtPresets)) {
        AppConfig cfg = GetConfigSnapshot();
        cfg.rtThreshold = kRtPresets[cmdId - IDM_PRESET_BASE].value;
        ApplyConfig(cfg);
        SaveIniThresholds(g_app.iniPath, cfg);
        LogLine("INFO", "RT threshold updated via menu: %.2f (ceiling=%d)",
                cfg.rtThreshold, ThresholdToCeiling(cfg.rtThreshold));
        UpdateTrayTooltip();
        return;
    }

    switch (cmdId) {
        case IDM_NUDGE_PLUS:
        case IDM_NUDGE_MINUS: {
            AppConfig cfg = GetConfigSnapshot();
            double delta = (cmdId == IDM_NUDGE_PLUS) ? 0.01 : -0.01;
            cfg.rtThreshold = ClampAndRoundThreshold(cfg.rtThreshold + delta);
            ApplyConfig(cfg);
            SaveIniThresholds(g_app.iniPath, cfg);
            LogLine("INFO", "RT threshold nudged via menu: %.2f (ceiling=%d)",
                    cfg.rtThreshold, ThresholdToCeiling(cfg.rtThreshold));
            UpdateTrayTooltip();
            break;
        }
        case IDM_TOGGLE_RUMBLE: {
            AppConfig cfg = GetConfigSnapshot();
            cfg.rumbleEnabled = !cfg.rumbleEnabled;
            ApplyConfig(cfg);
            SaveIniRumbleEnabled(g_app.iniPath, cfg);
            if (!cfg.rumbleEnabled) {
                g_app.rumble.Enqueue(0, 0, 0, true);
            }
            LogLine("INFO", "Rumble forwarding toggled via menu: %s",
                    cfg.rumbleEnabled ? "ON" : "OFF");
            UpdateTrayTooltip();
            break;
        }
        case IDM_RESET_CONN: {
            LogLine("INFO", "Manual connection reset requested");
            if (g_app.resetEvent) {
                SetEvent(g_app.resetEvent);
            }
            break;
        }
        case IDM_EDIT_INI: {
            if (!FileExists(g_app.iniPath)) {
                WriteDefaultIniFile(g_app.iniPath, GetConfigSnapshot());
            }
            std::wstring quotedPath = L"\"" + g_app.iniPath + L"\"";
            ShellExecuteW(nullptr, L"open", L"notepad.exe", quotedPath.c_str(), nullptr, SW_SHOWNORMAL);
            break;
        }
        case IDM_VIEW_LOG: {
            if (!FileExists(g_app.logPath)) {
                LogLine("INFO", "Log viewer opened");
            }
            if (FileExists(g_app.logPath)) {
                std::wstring quotedPath = L"\"" + g_app.logPath + L"\"";
                ShellExecuteW(nullptr, L"open", L"notepad.exe", quotedPath.c_str(), nullptr, SW_SHOWNORMAL);
            }
            break;
        }
        case IDM_RELOAD_INI: {
            AppConfig prev = GetConfigSnapshot();
            AppConfig cfg;
            LoadOrCreateIni(g_app.iniPath, cfg);
            ApplyConfig(cfg);
            if (prev.rumbleEnabled && !cfg.rumbleEnabled) {
                g_app.rumble.Enqueue(0, 0, 0, true);
            }
            LogLine("INFO", "Config reloaded: rt=%.2f lt=%.2f poll=%dms rumble=%d(%dms) log=%d",
                    cfg.rtThreshold, cfg.ltThreshold, cfg.pollIntervalMs,
                    cfg.rumbleEnabled ? 1 : 0, cfg.rumbleMinIntervalMs,
                    cfg.logEnabled ? 1 : 0);
            UpdateTrayTooltip();
            break;
        }
        case IDM_EXIT: {
            ShutdownCleanly("menu_exit");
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

        case WM_DEVICECHANGE:
            if (wParam == DBT_DEVNODES_CHANGED ||
                wParam == DBT_DEVICEARRIVAL ||
                wParam == DBT_DEVICEREMOVECOMPLETE) {
                g_app.deviceChangePending.store(true, std::memory_order_release);
            }
            return TRUE;

        case WM_COMMAND:
            HandleMenuCommand(hwnd, LOWORD(wParam));
            return 0;

        case WM_QUERYENDSESSION:
            return TRUE;

        case WM_ENDSESSION:
            if (wParam != FALSE) {
                ShutdownCleanly("wm_endsession");
            }
            return 0;

        case WM_CLOSE:
            ShutdownCleanly("wm_close");
            DestroyWindow(hwnd);
            return 0;

        case WM_DESTROY:
            ShutdownCleanly("wm_destroy");
            PostQuitMessage(0);
            return 0;

        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

// -----------------------------------------------------------------------------
// Command-Line Parsing (--rt <0.30-1.00> and --lt <0.30-1.00>)
// -----------------------------------------------------------------------------
bool ApplyCommandLineOverrides(AppConfig& cfg) {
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
                cfg.rtThreshold = parsed;
                modified = true;
            }
        } else if (_wcsnicmp(arg.c_str(), L"--rt=", 5) == 0) {
            if (ParseThresholdStrict(arg.c_str() + 5, parsed)) {
                cfg.rtThreshold = parsed;
                modified = true;
            }
        } else if (_wcsicmp(arg.c_str(), L"--lt") == 0 && i + 1 < argc) {
            if (ParseThresholdStrict(argv[++i], parsed)) {
                cfg.ltThreshold = parsed;
                modified = true;
            }
        } else if (_wcsnicmp(arg.c_str(), L"--lt=", 5) == 0) {
            if (ParseThresholdStrict(arg.c_str() + 5, parsed)) {
                cfg.ltThreshold = parsed;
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

    // 2. Resolve paths next to rt_fixer.exe and load/create config
    std::wstring exeDir = GetExeDirectory();
    g_app.iniPath = exeDir + L"\\" + kIniFileName;
    g_app.logPath = exeDir + L"\\" + kLogFileName;
    g_app.logOldPath = exeDir + L"\\" + kLogOldFileName;

    AppConfig cfg;
    LoadOrCreateIni(g_app.iniPath, cfg);
    bool cliOverrode = ApplyCommandLineOverrides(cfg);
    ApplyConfig(cfg);
    if (cliOverrode) {
        SaveIniThresholds(g_app.iniPath, cfg);
    }

    // 3. Dynamically load XInput (xinput1_4.dll -> xinput1_3.dll -> xinput9_1_0.dll)
    if (!g_app.xinput.Load()) {
        LogLine("ERROR", "Failed to load any XInput DLL (xinput1_4 / xinput1_3 / xinput9_1_0)");
        CloseHandle(hMutex);
        return 1;
    }

    LogLine("INFO", "rt_fixer started (pid=%lu, xinput=%s, rt=%.2f, lt=%.2f, poll=%dms, rumble=%d, rumble_interval=%dms)",
            static_cast<unsigned long>(GetCurrentProcessId()),
            g_app.xinput.loadedDllName,
            cfg.rtThreshold, cfg.ltThreshold, cfg.pollIntervalMs,
            cfg.rumbleEnabled ? 1 : 0, cfg.rumbleMinIntervalMs);

    // 4. Create hidden top-level message window (supports WM_ENDSESSION and TaskbarCreated)
    g_app.taskbarCreatedMsg = RegisterWindowMessageW(L"TaskbarCreated");

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = TrayWndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = kWindowClassName;
    if (!RegisterClassExW(&wc)) {
        LogLine("ERROR", "RegisterClassExW failed: err=%lu", static_cast<unsigned long>(GetLastError()));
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
        LogLine("ERROR", "CreateWindowExW failed: err=%lu", static_cast<unsigned long>(GetLastError()));
        g_app.xinput.Unload();
        CloseHandle(hMutex);
        return 1;
    }
    g_app.hwnd = hwnd;

    g_app.stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_app.resetEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_app.rumble.wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_app.stopEvent || !g_app.resetEvent || !g_app.rumble.wakeEvent) {
        LogLine("ERROR", "CreateEventW failed");
        if (g_app.stopEvent) CloseHandle(g_app.stopEvent);
        if (g_app.resetEvent) CloseHandle(g_app.resetEvent);
        if (g_app.rumble.wakeEvent) CloseHandle(g_app.rumble.wakeEvent);
        DestroyWindow(hwnd);
        g_app.xinput.Unload();
        CloseHandle(hMutex);
        return 1;
    }

    // 5. Register tray icon and launch rumble + polling background threads
    RegisterTrayIcon(hwnd);
    g_app.rumbleThreadHandle = CreateThread(nullptr, 0, RumbleThreadProc, nullptr, 0, nullptr);
    if (!g_app.rumbleThreadHandle) {
        LogLine("ERROR", "Failed to create rumble thread; rumble forwarding disabled");
        g_app.rumbleEnabled.store(false, std::memory_order_relaxed);
    }
    g_app.workerThread = std::thread(WorkerLoop);

    // 6. Standard Win32 message pump
    MSG msg = {};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    // 7. Final cleanup
    ShutdownCleanly("message_loop_exit");
    CloseHandle(g_app.stopEvent);
    CloseHandle(g_app.resetEvent);
    CloseHandle(g_app.rumble.wakeEvent);
    g_app.stopEvent = nullptr;
    g_app.resetEvent = nullptr;
    g_app.rumble.wakeEvent = nullptr;

    // Avoid unloading XInput if a wedged rumble thread is still stuck inside XInputSetState.
    if (!g_app.rumbleThreadTimedOut) {
        g_app.xinput.Unload();
    }
    CloseHandle(hMutex);
    return static_cast<int>(msg.wParam);
}
