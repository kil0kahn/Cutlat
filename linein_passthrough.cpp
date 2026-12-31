// linein_passthrough.cpp
// Low-latency WASAPI (Exclusive/Shared) Line-In -> Speakers passthrough
// Win32 GUI + System Tray + CLI + Built-in 64-bit 2.1 DSP (LR4 Crossover, EAPO EQ, Delay) + Task Scheduler Auto-Start.

#define NOMINMAX
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <sddl.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <endpointvolume.h>
#include <avrt.h>
#include <functiondiscoverykeys_devpkey.h>
#include <mmreg.h>
#include <ksmedia.h>

#include <algorithm>
namespace Gdiplus { using std::min; using std::max; }
#include <gdiplus.h>
#include <uxtheme.h>
#include <dwmapi.h>

#include "udp_receiver.h"
#include "bt_receiver.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef _MSC_VER
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "avrt.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")
#pragma comment(lib, "uxtheme.lib")
#pragma comment(lib, "dwmapi.lib")

// ============================================================================
// Dark-mode palette mapping (light palette -> dark equivalent, text stays readable)
// ============================================================================
static bool g_dark = false;

static void DarkMapRgb(int& r, int& g, int& b) {
    struct Fix { int r, g, b, nr, ng, nb; };
    static const Fix fixed[] = {
        { 244, 246, 248,  20,  24,  28 },   // window body
        { 255, 255, 255,  31,  37,  43 },   // card / edit surface
        { 232, 237, 241,  38,  46,  54 },   // tab strip / status bar
        { 242, 245, 248,  26,  31,  36 },   // disabled edit
        { 118, 185,   0, 118, 185,   0 },   // brand accent stays identical
    };
    for (const auto& f : fixed) {
        if (r == f.r && g == f.g && b == f.b) { r = f.nr; g = f.ng; b = f.nb; return; }
    }
    float rf = r / 255.0f, gf = g / 255.0f, bf = b / 255.0f;
    float mx = std::max(rf, std::max(gf, bf)), mn = std::min(rf, std::min(gf, bf));
    float L = (mx + mn) * 0.5f, d = mx - mn, H = 0.0f, S = 0.0f;
    if (d > 1e-6f) {
        S = d / (1.0f - std::fabs(2.0f * L - 1.0f));
        if (mx == rf)      H = std::fmod((gf - bf) / d, 6.0f);
        else if (mx == gf) H = (bf - rf) / d + 2.0f;
        else               H = (rf - gf) / d + 4.0f;
        if (H < 0) H += 6.0f;
    }
    float Ln;
    if (S < 0.25f) { Ln = 0.10f + 0.80f * (1.0f - L); S = std::min(S, 0.15f); }   // neutrals: invert
    else if (L < 0.5f) Ln = 0.58f + (0.5f - L) * 0.30f;                           // saturated text/glyph: lighten
    else Ln = 0.08f + (1.0f - L) * 0.55f;                                         // saturated light tint: darken
    float C = (1.0f - std::fabs(2.0f * Ln - 1.0f)) * S;
    float X = C * (1.0f - std::fabs(std::fmod(H, 2.0f) - 1.0f));
    float m = Ln - C * 0.5f, r1 = 0, g1 = 0, b1 = 0;
    int hi = static_cast<int>(H);
    switch (hi) {
        case 0: r1 = C; g1 = X; break;
        case 1: r1 = X; g1 = C; break;
        case 2: g1 = C; b1 = X; break;
        case 3: g1 = X; b1 = C; break;
        case 4: r1 = X; b1 = C; break;
        default: r1 = C; b1 = X; break;
    }
    r = std::clamp(static_cast<int>(std::lround((r1 + m) * 255.0f)), 0, 255);
    g = std::clamp(static_cast<int>(std::lround((g1 + m) * 255.0f)), 0, 255);
    b = std::clamp(static_cast<int>(std::lround((b1 + m) * 255.0f)), 0, 255);
}

static COLORREF TR(int r, int g, int b) {
    if (g_dark) DarkMapRgb(r, g, b);
    return RGB(r, g, b);
}

static Gdiplus::Color TC(int r, int g, int b) {
    if (g_dark) DarkMapRgb(r, g, b);
    return Gdiplus::Color(255, static_cast<BYTE>(r), static_cast<BYTE>(g), static_cast<BYTE>(b));
}
#endif

static constexpr double kPi = 3.14159265358979323846;
static constexpr double kSqrt2Inv = 0.70710678118654752440;
static constexpr wchar_t kAppClass[] = L"LineInPassthroughWnd";
static constexpr wchar_t kAppTitle[] = L"Cutlat Audio Bridge & 2.1 DSP";
static constexpr wchar_t kTaskName[] = L"LineInPassthrough";
static constexpr wchar_t kMutexName[] = L"Local\\LineInPassthrough_SingleInstance_V2";

// Custom window messages
static constexpr UINT WM_APP_TRAY        = WM_APP + 1;
static constexpr UINT WM_APP_LOG         = WM_APP + 2;
static constexpr UINT WM_APP_STATE       = WM_APP + 3;
static constexpr UINT WM_APP_SHOW_WINDOW = WM_APP + 4;

// Embedded Icon Resource IDs (resource.rc)
static constexpr UINT IDI_APP_RUNNING    = 101;
static constexpr UINT IDI_APP_STOPPED    = 102;

// Tray menu IDs
static constexpr UINT IDM_TRAY_SHOW      = 4001;
static constexpr UINT IDM_TRAY_TOGGLE    = 4002;
static constexpr UINT IDM_TRAY_RELOAD    = 4003;
static constexpr UINT IDM_TRAY_BT_TOGGLE = 4004;
static constexpr UINT IDM_TRAY_BT_NEXT   = 4005;
static constexpr UINT IDM_TRAY_BT_PREV   = 4006;
static constexpr UINT IDM_TRAY_EXIT      = 4007;

// Timer IDs
static constexpr UINT_PTR IDT_TELEMETRY  = 1;
static constexpr UINT_PTR IDT_MARQUEE    = 2;
static constexpr UINT_PTR IDT_HOVER      = 3;

// Control IDs
enum CtrlId {
    IDC_TAB_MAIN = 1000,
    IDC_ST_HEADER_ICON,
    IDC_ED_HEADER_BADGE,

    IDC_RAD_SRC_LINEIN,
    IDC_RAD_SRC_WIFI,
    IDC_RAD_SRC_BT,
    IDC_CB_INPUT,
    IDC_CB_OUTPUT,
    IDC_BTN_REFRESH,
    IDC_CHK_EXCL_IN,
    IDC_CHK_EXCL_OUT,

    IDC_ED_UDP_PORT,
    IDC_ED_WIFI_BUF,
    IDC_ED_WIFI_TRIM,
    IDC_BTN_APPLY_WIFI,
    IDC_ST_BUF_RANGE,
    IDC_BTN_BT_CONNECT,
    IDC_BTN_BT_PREV,
    IDC_BTN_BT_PLAYPAUSE,
    IDC_BTN_BT_NEXT,
    IDC_ED_BT_TRACK,

    // GPU-Z style dedicated read-only sensor fields
    IDC_ED_S_STATE,
    IDC_ED_S_CODEC,
    IDC_ED_S_BUF,
    IDC_ED_S_DRIFT,
    IDC_ED_S_VOL,
    IDC_ED_S_GAP,
    IDC_ED_S_LOST,
    IDC_ED_S_UNDERRUN,
    IDC_ED_S_OVERRUN,
    IDC_ED_S_RATE,

    IDC_CHK_DSP_EN,
    IDC_ED_XO_HZ,
    IDC_ED_SUB_PREAMP,
    IDC_ED_MASTER_TRIM,
    IDC_ED_LR_DELAY,
    IDC_ED_SUB_DELAY,
    IDC_CHK_LR_HS,
    IDC_ED_LR_HS_FREQ,
    IDC_ED_LR_HS_GAIN,
    IDC_ED_LR_EQ,
    IDC_BTN_BROWSE_LR,
    IDC_BTN_CLEAR_LR,
    IDC_ED_SUB_EQ,
    IDC_BTN_BROWSE_SUB,
    IDC_BTN_CLEAR_SUB,
    IDC_BTN_RELOAD_DSP,

    IDC_BTN_START_STOP,
    IDC_BTN_SAVE,
    IDC_BTN_TRAY,
    IDC_BTN_CLOSE_APP,
    IDC_BTN_THEME,
    IDC_BTN_TASK,
    IDC_CHK_CLOSE_TRAY,
    IDC_ST_TASK_STATUS,
    IDC_ED_LOG,
    IDC_ED_STATUS_TIP
};

// ============================================================================
// Utilities & COM Helper
// ============================================================================

template <typename T>
struct ComPtr {
    T* ptr = nullptr;
    ~ComPtr() { Reset(); }
    ComPtr() = default;
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;
    void Reset() {
        if (ptr) {
            ptr->Release();
            ptr = nullptr;
        }
    }
    T** Put() {
        Reset();
        return &ptr;
    }
    T* operator->() const { return ptr; }
    explicit operator bool() const { return ptr != nullptr; }
};

std::wstring ToLower(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return s;
}

std::string ToLowerA(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::wstring TrimW(const std::wstring& s) {
    size_t a = s.find_first_not_of(L" \t\r\n");
    if (a == std::wstring::npos) return L"";
    size_t b = s.find_last_not_of(L" \t\r\n");
    return s.substr(a, b - a + 1);
}

std::string TrimA(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

std::wstring GetExePath() {
    wchar_t buf[MAX_PATH] = {};
    DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return std::wstring(buf, len);
}

std::wstring GetExeDir() {
    std::wstring p = GetExePath();
    size_t pos = p.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? L"." : p.substr(0, pos);
}

std::wstring GetIniPath() {
    return GetExeDir() + L"\\linein_passthrough.ini";
}

std::wstring FormatDouble(double v, int prec = 2) {
    std::wostringstream oss;
    oss << std::fixed << std::setprecision(prec) << v;
    return oss.str();
}

double ParseDoubleSafe(const std::wstring& s, double defVal) {
    try {
        std::wstring t = TrimW(s);
        if (t.empty()) return defVal;
        size_t idx = 0;
        double v = std::stod(t, &idx);
        return std::isfinite(v) ? v : defVal;
    } catch (...) {
        return defVal;
    }
}

std::wstring XmlEscape(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size() + 16);
    for (wchar_t c : s) {
        switch (c) {
            case L'&':  out += L"&amp;";  break;
            case L'<':  out += L"&lt;";   break;
            case L'>':  out += L"&gt;";   break;
            case L'"':  out += L"&quot;"; break;
            case L'\'': out += L"&apos;"; break;
            default:    out += c;         break;
        }
    }
    return out;
}

// ============================================================================
// Configuration Structure & INI Persistence
// ============================================================================

enum class InputSource {
    LineIn = 0,
    WifiUdp = 1,
    BluetoothA2dp = 2
};

struct AppConfig {
    InputSource inputSource = InputSource::LineIn;
    std::wstring inDevice   = L"Line (Realtek USB2.0 Audio)";
    std::wstring outDevice  = L"Speakers (Realtek USB2.0 Audio)";
    bool exclusiveIn        = true;
    bool exclusiveOut       = false;

    int udpPort             = 9090;
    double wifiBufferMs     = 30.0;
    double wifiTrimDb       = -14.0;

    double btBufferMs       = 25.0;
    double btTrimDb         = 0.0;
    bool btAutoConnect      = true;

    bool dspEnabled         = true;
    double crossoverHz      = 80.0;
    double subPreampDb      = 1.0;
    double masterTrimDb     = 0.0;
    double lrDelayMs        = 3.75;
    double subDelayMs       = 0.0;

    bool lrHsEnabled        = true;
    double lrHsFreqHz       = 13000.0;
    double lrHsGainDb       = -5.0;

    std::wstring lrEqFile;
    std::wstring subEqFile;

    bool closeToTray        = true;
    bool darkMode           = false;
};

static std::wstring ReadIniStr(const wchar_t* sec, const wchar_t* key, const std::wstring& defVal, const std::wstring& ini) {
    wchar_t buf[2048] = {};
    GetPrivateProfileStringW(sec, key, defVal.c_str(), buf, 2048, ini.c_str());
    return buf;
}

static bool ReadIniBool(const wchar_t* sec, const wchar_t* key, bool defVal, const std::wstring& ini) {
    return GetPrivateProfileIntW(sec, key, defVal ? 1 : 0, ini.c_str()) != 0;
}

static double ReadIniDouble(const wchar_t* sec, const wchar_t* key, double defVal, const std::wstring& ini) {
    std::wstring s = ReadIniStr(sec, key, FormatDouble(defVal, 4), ini);
    return ParseDoubleSafe(s, defVal);
}

void LoadConfigIni(AppConfig& cfg) {
    std::wstring ini = GetIniPath();
    if (GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES) return;

    std::wstring srcStr = ToLower(TrimW(ReadIniStr(L"Audio", L"InputSource", L"LineIn", ini)));
    if (srcStr == L"wifiudp" || srcStr == L"wifi" || srcStr == L"1") {
        cfg.inputSource = InputSource::WifiUdp;
    } else if (srcStr == L"bluetootha2dp" || srcStr == L"bt" || srcStr == L"bluetooth" || srcStr == L"2") {
        cfg.inputSource = InputSource::BluetoothA2dp;
    } else {
        cfg.inputSource = InputSource::LineIn;
    }
    cfg.inDevice      = ReadIniStr(L"Audio", L"InputDevice", cfg.inDevice, ini);
    cfg.outDevice     = ReadIniStr(L"Audio", L"OutputDevice", cfg.outDevice, ini);
    cfg.exclusiveIn   = ReadIniBool(L"Audio", L"ExclusiveIn", cfg.exclusiveIn, ini);
    cfg.exclusiveOut  = ReadIniBool(L"Audio", L"ExclusiveOut", cfg.exclusiveOut, ini);

    cfg.udpPort       = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"WiFi", L"UdpPort", cfg.udpPort, ini.c_str())), 1024, 65535);
    cfg.wifiBufferMs  = std::clamp(ReadIniDouble(L"WiFi", L"JitterBufferMs", cfg.wifiBufferMs, ini), 15.0, 80.0);
    cfg.wifiTrimDb    = std::clamp(ReadIniDouble(L"WiFi", L"WifiTrimDb", cfg.wifiTrimDb, ini), -60.0, 12.0);

    cfg.btBufferMs    = std::clamp(ReadIniDouble(L"Bluetooth", L"BufferMs", cfg.btBufferMs, ini), 10.0, 100.0);
    cfg.btTrimDb      = std::clamp(ReadIniDouble(L"Bluetooth", L"BtTrimDb", cfg.btTrimDb, ini), -60.0, 12.0);
    cfg.btAutoConnect = ReadIniBool(L"Bluetooth", L"AutoConnect", cfg.btAutoConnect, ini);

    cfg.dspEnabled    = ReadIniBool(L"DSP", L"Enabled", cfg.dspEnabled, ini);
    cfg.crossoverHz   = ReadIniDouble(L"DSP", L"CrossoverHz", cfg.crossoverHz, ini);
    cfg.subPreampDb   = ReadIniDouble(L"DSP", L"SubPreampDb", cfg.subPreampDb, ini);
    cfg.masterTrimDb  = ReadIniDouble(L"DSP", L"MasterTrimDb", cfg.masterTrimDb, ini);
    cfg.lrDelayMs     = ReadIniDouble(L"DSP", L"LrDelayMs", cfg.lrDelayMs, ini);
    cfg.subDelayMs    = ReadIniDouble(L"DSP", L"SubDelayMs", cfg.subDelayMs, ini);

    cfg.lrHsEnabled   = ReadIniBool(L"DSP", L"LrHsEnabled", cfg.lrHsEnabled, ini);
    cfg.lrHsFreqHz    = ReadIniDouble(L"DSP", L"LrHsFreqHz", cfg.lrHsFreqHz, ini);
    cfg.lrHsGainDb    = ReadIniDouble(L"DSP", L"LrHsGainDb", cfg.lrHsGainDb, ini);

    cfg.lrEqFile      = ReadIniStr(L"DSP", L"LrEqFile", cfg.lrEqFile, ini);
    cfg.subEqFile     = ReadIniStr(L"DSP", L"SubEqFile", cfg.subEqFile, ini);

    cfg.closeToTray   = ReadIniBool(L"UI", L"CloseToTray", cfg.closeToTray, ini);
    cfg.darkMode      = ReadIniBool(L"UI", L"DarkMode", cfg.darkMode, ini);
}

void SaveConfigIni(const AppConfig& cfg) {
    std::wstring ini = GetIniPath();
    const wchar_t* srcName = (cfg.inputSource == InputSource::WifiUdp) ? L"WifiUdp" :
                             (cfg.inputSource == InputSource::BluetoothA2dp) ? L"BluetoothA2dp" : L"LineIn";
    WritePrivateProfileStringW(L"Audio", L"InputSource",  srcName, ini.c_str());
    WritePrivateProfileStringW(L"Audio", L"InputDevice",  cfg.inDevice.c_str(), ini.c_str());
    WritePrivateProfileStringW(L"Audio", L"OutputDevice", cfg.outDevice.c_str(), ini.c_str());
    WritePrivateProfileStringW(L"Audio", L"ExclusiveIn",  cfg.exclusiveIn ? L"1" : L"0", ini.c_str());
    WritePrivateProfileStringW(L"Audio", L"ExclusiveOut", cfg.exclusiveOut ? L"1" : L"0", ini.c_str());

    WritePrivateProfileStringW(L"WiFi",  L"UdpPort",        std::to_wstring(cfg.udpPort).c_str(), ini.c_str());
    WritePrivateProfileStringW(L"WiFi",  L"JitterBufferMs", FormatDouble(cfg.wifiBufferMs, 1).c_str(), ini.c_str());
    WritePrivateProfileStringW(L"WiFi",  L"WifiTrimDb",     FormatDouble(cfg.wifiTrimDb, 1).c_str(), ini.c_str());

    WritePrivateProfileStringW(L"Bluetooth", L"BufferMs",    FormatDouble(cfg.btBufferMs, 1).c_str(), ini.c_str());
    WritePrivateProfileStringW(L"Bluetooth", L"BtTrimDb",    FormatDouble(cfg.btTrimDb, 1).c_str(), ini.c_str());
    WritePrivateProfileStringW(L"Bluetooth", L"AutoConnect", cfg.btAutoConnect ? L"1" : L"0", ini.c_str());

    WritePrivateProfileStringW(L"DSP", L"Enabled",      cfg.dspEnabled ? L"1" : L"0", ini.c_str());
    WritePrivateProfileStringW(L"DSP", L"CrossoverHz",  FormatDouble(cfg.crossoverHz, 2).c_str(), ini.c_str());
    WritePrivateProfileStringW(L"DSP", L"SubPreampDb",  FormatDouble(cfg.subPreampDb, 2).c_str(), ini.c_str());
    WritePrivateProfileStringW(L"DSP", L"MasterTrimDb", FormatDouble(cfg.masterTrimDb, 2).c_str(), ini.c_str());
    WritePrivateProfileStringW(L"DSP", L"LrDelayMs",    FormatDouble(cfg.lrDelayMs, 3).c_str(), ini.c_str());
    WritePrivateProfileStringW(L"DSP", L"SubDelayMs",   FormatDouble(cfg.subDelayMs, 3).c_str(), ini.c_str());

    WritePrivateProfileStringW(L"DSP", L"LrHsEnabled",  cfg.lrHsEnabled ? L"1" : L"0", ini.c_str());
    WritePrivateProfileStringW(L"DSP", L"LrHsFreqHz",   FormatDouble(cfg.lrHsFreqHz, 2).c_str(), ini.c_str());
    WritePrivateProfileStringW(L"DSP", L"LrHsGainDb",   FormatDouble(cfg.lrHsGainDb, 2).c_str(), ini.c_str());

    WritePrivateProfileStringW(L"DSP", L"LrEqFile",     cfg.lrEqFile.c_str(), ini.c_str());
    WritePrivateProfileStringW(L"DSP", L"SubEqFile",    cfg.subEqFile.c_str(), ini.c_str());

    WritePrivateProfileStringW(L"UI",  L"CloseToTray",  cfg.closeToTray ? L"1" : L"0", ini.c_str());
    WritePrivateProfileStringW(L"UI",  L"DarkMode",     cfg.darkMode ? L"1" : L"0", ini.c_str());
}

// ============================================================================
// 64-bit Double-Precision DSP Engine (RBJ Biquads + EAPO Parser + Delay)
// ============================================================================

enum class FilterType {
    Peaking,
    LowPass,
    HighPass,
    LowShelf,
    HighShelf,
    Notch
};

struct FilterSpec {
    FilterType type = FilterType::Peaking;
    double freqHz   = 1000.0;
    double gainDb   = 0.0;
    double q        = kSqrt2Inv;
    bool useShelfSlope = false; // true when HS/LS has no explicit Q (EAPO default S=0.9)
};

struct Biquad {
    double b0 = 1.0, b1 = 0.0, b2 = 0.0;
    double a1 = 0.0, a2 = 0.0;
    double z1 = 0.0, z2 = 0.0;

    void Reset() { z1 = z2 = 0.0; }

    inline double Process(double x) {
        double y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }

    static Biquad FromSpec(const FilterSpec& spec, double sampleRate) {
        Biquad bq;
        if (sampleRate <= 0.0) return bq;

        double fc = std::clamp(spec.freqHz, 5.0, sampleRate * 0.495);
        double q  = std::clamp(spec.q, 0.05, 100.0);
        double w0 = 2.0 * kPi * fc / sampleRate;
        double c  = std::cos(w0);
        double s  = std::sin(w0);
        double A  = std::pow(10.0, spec.gainDb / 40.0);

        double a0 = 1.0, a1 = 0.0, a2 = 0.0;
        double b0 = 1.0, b1 = 0.0, b2 = 0.0;

        switch (spec.type) {
            case FilterType::Peaking: {
                if (std::abs(spec.gainDb) < 1e-6) return bq;
                double alpha = s / (2.0 * q);
                b0 = 1.0 + alpha * A;
                b1 = -2.0 * c;
                b2 = 1.0 - alpha * A;
                a0 = 1.0 + alpha / A;
                a1 = -2.0 * c;
                a2 = 1.0 - alpha / A;
                break;
            }
            case FilterType::LowPass: {
                double alpha = s / (2.0 * q);
                b0 = (1.0 - c) * 0.5;
                b1 = 1.0 - c;
                b2 = (1.0 - c) * 0.5;
                a0 = 1.0 + alpha;
                a1 = -2.0 * c;
                a2 = 1.0 - alpha;
                break;
            }
            case FilterType::HighPass: {
                double alpha = s / (2.0 * q);
                b0 = (1.0 + c) * 0.5;
                b1 = -(1.0 + c);
                b2 = (1.0 + c) * 0.5;
                a0 = 1.0 + alpha;
                a1 = -2.0 * c;
                a2 = 1.0 - alpha;
                break;
            }
            case FilterType::LowShelf: {
                if (std::abs(spec.gainDb) < 1e-6) return bq;
                double alpha = spec.useShelfSlope
                    ? (s * 0.5 * std::sqrt(std::max(0.0, (A + 1.0 / A) * (1.0 / 0.9 - 1.0) + 2.0)))
                    : (s / (2.0 * q));
                double t = 2.0 * std::sqrt(A) * alpha;
                b0 = A * ((A + 1.0) - (A - 1.0) * c + t);
                b1 = 2.0 * A * ((A - 1.0) - (A + 1.0) * c);
                b2 = A * ((A + 1.0) - (A - 1.0) * c - t);
                a0 = (A + 1.0) + (A - 1.0) * c + t;
                a1 = -2.0 * ((A - 1.0) + (A + 1.0) * c);
                a2 = (A + 1.0) + (A - 1.0) * c - t;
                break;
            }
            case FilterType::HighShelf: {
                if (std::abs(spec.gainDb) < 1e-6) return bq;
                double alpha = spec.useShelfSlope
                    ? (s * 0.5 * std::sqrt(std::max(0.0, (A + 1.0 / A) * (1.0 / 0.9 - 1.0) + 2.0)))
                    : (s / (2.0 * q));
                double t = 2.0 * std::sqrt(A) * alpha;
                b0 = A * ((A + 1.0) + (A - 1.0) * c + t);
                b1 = -2.0 * A * ((A - 1.0) + (A + 1.0) * c);
                b2 = A * ((A + 1.0) + (A - 1.0) * c - t);
                a0 = (A + 1.0) - (A - 1.0) * c + t;
                a1 = 2.0 * ((A - 1.0) - (A + 1.0) * c);
                a2 = (A + 1.0) - (A - 1.0) * c - t;
                break;
            }
            case FilterType::Notch: {
                double alpha = s / (2.0 * q);
                b0 = 1.0;
                b1 = -2.0 * c;
                b2 = 1.0;
                a0 = 1.0 + alpha;
                a1 = -2.0 * c;
                a2 = 1.0 - alpha;
                break;
            }
        }

        if (std::abs(a0) > 1e-12) {
            bq.b0 = b0 / a0;
            bq.b1 = b1 / a0;
            bq.b2 = b2 / a0;
            bq.a1 = a1 / a0;
            bq.a2 = a2 / a0;
        }
        return bq;
    }
};

struct DelayLine {
    std::vector<double> buf;
    size_t delaySamples = 0;
    size_t pos = 0;

    void Init(size_t samples) {
        delaySamples = samples;
        buf.assign(std::max<size_t>(samples, 1), 0.0);
        pos = 0;
    }

    inline double Process(double x) {
        if (delaySamples == 0) return x;
        double y = buf[pos];
        buf[pos] = x;
        pos = (pos + 1) % delaySamples;
        return y;
    }
};

struct ParsedEqFile {
    std::vector<FilterSpec> filters;
    double preampDb = 0.0;
    bool loaded = false;
};

ParsedEqFile ParseEapoEqFile(const std::wstring& path) {
    ParsedEqFile res;
    if (path.empty()) return res;

    // Open using wide path (MSVC supports std::ifstream(const wchar_t*))
    std::ifstream in{ std::filesystem::path(path) };
    if (!in.is_open()) return res;
    res.loaded = true;

    std::string line;
    while (std::getline(in, line)) {
        // Strip UTF-8 BOM if present
        if (line.size() >= 3 &&
            static_cast<unsigned char>(line[0]) == 0xEF &&
            static_cast<unsigned char>(line[1]) == 0xBB &&
            static_cast<unsigned char>(line[2]) == 0xBF) {
            line.erase(0, 3);
        }
        line = TrimA(line);
        if (line.empty() || line[0] == '#') continue;

        std::string lower = ToLowerA(line);

        // Parse "Preamp: X dB"
        if (lower.rfind("preamp:", 0) == 0) {
            std::istringstream iss(line.substr(7));
            double db = 0.0;
            if (iss >> db) res.preampDb += db;
            continue;
        }

        // Parse "Filter [N]: ON <TYPE> Fc <f> Hz [Gain <g> dB] [Q <q>]"
        if (lower.rfind("filter", 0) != 0) continue;
        size_t colon = line.find(':');
        if (colon == std::string::npos) continue;

        std::istringstream iss(line.substr(colon + 1));
        std::vector<std::string> tok;
        std::string t;
        while (iss >> t) tok.push_back(t);
        if (tok.size() < 2) continue;

        if (ToLowerA(tok[0]) != "on") continue;
        std::string ftype = ToLowerA(tok[1]);
        if (ftype == "none") continue;

        FilterSpec spec;
        bool validType = true;
        if (ftype == "pk" || ftype == "peq") {
            spec.type = FilterType::Peaking;
            spec.q = 1.41;
        } else if (ftype == "lp" || ftype == "lpq") {
            spec.type = FilterType::LowPass;
            spec.q = kSqrt2Inv;
        } else if (ftype == "hp" || ftype == "hpq") {
            spec.type = FilterType::HighPass;
            spec.q = kSqrt2Inv;
        } else if (ftype == "ls" || ftype == "lsc" || ftype == "lsq") {
            spec.type = FilterType::LowShelf;
            spec.useShelfSlope = (ftype != "lsq");
            spec.q = kSqrt2Inv;
        } else if (ftype == "hs" || ftype == "hsc" || ftype == "hsq") {
            spec.type = FilterType::HighShelf;
            spec.useShelfSlope = (ftype != "hsq");
            spec.q = kSqrt2Inv;
        } else if (ftype == "no") {
            spec.type = FilterType::Notch;
            spec.q = 30.0;
        } else {
            validType = false;
        }
        if (!validType) continue;

        bool hasFc = false;
        for (size_t i = 2; i < tok.size(); ++i) {
            std::string k = ToLowerA(tok[i]);
            if (k == "fc" && i + 1 < tok.size()) {
                try { spec.freqHz = std::stod(tok[++i]); hasFc = true; } catch (...) {}
            } else if (k == "gain" && i + 1 < tok.size()) {
                try { spec.gainDb = std::stod(tok[++i]); } catch (...) {}
            } else if (k == "q" && i + 1 < tok.size()) {
                try { spec.q = std::stod(tok[++i]); spec.useShelfSlope = false; } catch (...) {}
            }
        }

        if (hasFc && spec.freqHz > 0.0) {
            res.filters.push_back(spec);
        }
    }
    return res;
}

struct DspProcessor {
    bool enabled = false;
    double masterGain = 1.0;
    double lrGain     = 1.0;
    double subGain    = 1.0;

    std::vector<Biquad> chainL;
    std::vector<Biquad> chainR;
    std::vector<Biquad> chainSub;

    DelayLine delayL;
    DelayLine delayR;
    DelayLine delaySub;

    // Summary info for logging
    size_t lrEqCount = 0;
    size_t subEqCount = 0;
    size_t lrDelaySamples = 0;
    size_t subDelaySamples = 0;
    bool lrFileLoaded = false;
    bool subFileLoaded = false;

    void Build(const AppConfig& cfg, double sampleRate) {
        enabled = cfg.dspEnabled;
        chainL.clear();
        chainR.clear();
        chainSub.clear();
        lrEqCount = subEqCount = 0;
        lrDelaySamples = subDelaySamples = 0;
        lrFileLoaded = subFileLoaded = false;

        masterGain = std::pow(10.0, cfg.masterTrimDb / 20.0);
        lrGain     = 1.0;
        subGain    = std::pow(10.0, cfg.subPreampDb / 20.0);

        if (!enabled) {
            delayL.Init(0);
            delayR.Init(0);
            delaySub.Init(0);
            return;
        }

        // 1. 4th-order Linkwitz-Riley (2x cascaded 2nd-order Butterworth, Q=0.7071) crossover
        if (cfg.crossoverHz >= 20.0 && cfg.crossoverHz < sampleRate * 0.45) {
            FilterSpec hpSpec;
            hpSpec.type = FilterType::HighPass;
            hpSpec.freqHz = cfg.crossoverHz;
            hpSpec.q = kSqrt2Inv;

            FilterSpec lpSpec;
            lpSpec.type = FilterType::LowPass;
            lpSpec.freqHz = cfg.crossoverHz;
            lpSpec.q = kSqrt2Inv;

            Biquad hp = Biquad::FromSpec(hpSpec, sampleRate);
            Biquad lp = Biquad::FromSpec(lpSpec, sampleRate);

            chainL.push_back(hp);
            chainL.push_back(hp);
            chainR.push_back(hp);
            chainR.push_back(hp);
            chainSub.push_back(lp);
            chainSub.push_back(lp);
        }

        // 2. Parse & append LR calibration EQ
        if (!cfg.lrEqFile.empty()) {
            ParsedEqFile lrEq = ParseEapoEqFile(cfg.lrEqFile);
            lrFileLoaded = lrEq.loaded;
            lrGain *= std::pow(10.0, lrEq.preampDb / 20.0);
            for (const auto& f : lrEq.filters) {
                Biquad bq = Biquad::FromSpec(f, sampleRate);
                chainL.push_back(bq);
                chainR.push_back(bq);
                ++lrEqCount;
            }
        }

        // 3. Optional LR High-Shelf (matches config.txt: Filter: ON HS Fc 13000 Hz Gain -5 dB)
        if (cfg.lrHsEnabled && std::abs(cfg.lrHsGainDb) > 1e-4) {
            FilterSpec hs;
            hs.type = FilterType::HighShelf;
            hs.freqHz = cfg.lrHsFreqHz;
            hs.gainDb = cfg.lrHsGainDb;
            hs.useShelfSlope = true;
            Biquad bq = Biquad::FromSpec(hs, sampleRate);
            chainL.push_back(bq);
            chainR.push_back(bq);
        }

        // 4. Parse & append Sub calibration EQ
        if (!cfg.subEqFile.empty()) {
            ParsedEqFile subEq = ParseEapoEqFile(cfg.subEqFile);
            subFileLoaded = subEq.loaded;
            subGain *= std::pow(10.0, subEq.preampDb / 20.0);
            for (const auto& f : subEq.filters) {
                chainSub.push_back(Biquad::FromSpec(f, sampleRate));
                ++subEqCount;
            }
        }

        // 5. Channel alignment delays
        double clampedLrMs  = std::clamp(cfg.lrDelayMs,  0.0, 200.0);
        double clampedSubMs = std::clamp(cfg.subDelayMs, 0.0, 200.0);
        lrDelaySamples  = static_cast<size_t>(std::llround(clampedLrMs  * sampleRate / 1000.0));
        subDelaySamples = static_cast<size_t>(std::llround(clampedSubMs * sampleRate / 1000.0));
        delayL.Init(lrDelaySamples);
        delayR.Init(lrDelaySamples);
        delaySub.Init(subDelaySamples);
    }

    inline void ProcessFrame(double inL, double inR, double& outL, double& outR, double& outSub) {
        if (!enabled) {
            outL = inL;
            outR = inR;
            outSub = 0.0;
            return;
        }

        double l = inL * masterGain;
        double r = inR * masterGain;
        double s = 0.5 * (l + r);

        for (auto& bq : chainL)   l = bq.Process(l);
        for (auto& bq : chainR)   r = bq.Process(r);
        for (auto& bq : chainSub) s = bq.Process(s);

        l = delayL.Process(l) * lrGain;
        r = delayR.Process(r) * lrGain;
        s = delaySub.Process(s) * subGain;

        outL   = std::clamp(l, -1.0, 1.0);
        outR   = std::clamp(r, -1.0, 1.0);
        outSub = std::clamp(s, -1.0, 1.0);
    }
};

// ============================================================================
// Audio Engine (WASAPI Exclusive/Shared Capture + Exclusive/Shared Render)
// ============================================================================

struct DeviceInfo {
    std::wstring id;
    std::wstring name;
};

enum class SampleFmt {
    Float32,
    Int32,
    Int24In32,
    Int24Packed,
    Int16
};

struct StereoRingBuffer {
    std::vector<float> data;
    size_t capacityFrames = 0;
    size_t readPos = 0;
    size_t writePos = 0;
    size_t count = 0;

    void Init(size_t frames) {
        capacityFrames = std::max<size_t>(frames, 64);
        data.assign(capacityFrames * 2, 0.0f);
        readPos = writePos = count = 0;
    }

    void Push(float l, float r) {
        if (count == capacityFrames) {
            readPos = (readPos + 1) % capacityFrames;
            --count;
        }
        data[writePos * 2]     = l;
        data[writePos * 2 + 1] = r;
        writePos = (writePos + 1) % capacityFrames;
        ++count;
    }

    bool Pop(float& l, float& r) {
        if (count == 0) return false;
        l = data[readPos * 2];
        r = data[readPos * 2 + 1];
        readPos = (readPos + 1) % capacityFrames;
        --count;
        return true;
    }

    void TrimTo(size_t maxFrames) {
        if (count > maxFrames) {
            size_t drop = count - maxFrames;
            readPos = (readPos + drop) % capacityFrames;
            count = maxFrames;
        }
    }
};

std::vector<DeviceInfo> EnumerateDevices(IMMDeviceEnumerator* enumerator, EDataFlow flow) {
    std::vector<DeviceInfo> result;
    ComPtr<IMMDeviceCollection> collection;
    if (FAILED(enumerator->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, collection.Put()))) {
        return result;
    }

    UINT count = 0;
    collection->GetCount(&count);
    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> dev;
        if (FAILED(collection->Item(i, dev.Put()))) continue;

        LPWSTR id = nullptr;
        dev->GetId(&id);

        std::wstring name = L"Unknown Device";
        ComPtr<IPropertyStore> props;
        if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, props.Put()))) {
            PROPVARIANT var;
            PropVariantInit(&var);
            if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &var)) && var.vt == VT_LPWSTR) {
                name = var.pwszVal;
            }
            PropVariantClear(&var);
        }

        if (id) {
            result.push_back({ id, name });
            CoTaskMemFree(id);
        }
    }
    return result;
}

HRESULT FindDevice(IMMDeviceEnumerator* enumerator, EDataFlow flow,
                   const std::wstring& query, IMMDevice** outDev, std::wstring& matchedName) {
    if (query.empty()) {
        HRESULT hr = enumerator->GetDefaultAudioEndpoint(flow, eConsole, outDev);
        if (SUCCEEDED(hr)) matchedName = L"(Default Device)";
        return hr;
    }

    if (SUCCEEDED(enumerator->GetDevice(query.c_str(), outDev))) {
        matchedName = query;
        return S_OK;
    }

    std::wstring qLower = ToLower(query);
    auto devs = EnumerateDevices(enumerator, flow);
    // Exact case-insensitive name match first
    for (const auto& d : devs) {
        if (ToLower(d.name) == qLower) {
            matchedName = d.name;
            return enumerator->GetDevice(d.id.c_str(), outDev);
        }
    }
    // Substring match fallback
    for (const auto& d : devs) {
        if (ToLower(d.name).find(qLower) != std::wstring::npos) {
            matchedName = d.name;
            return enumerator->GetDevice(d.id.c_str(), outDev);
        }
    }
    return E_NOTFOUND;
}

bool IsFloat32Format(const WAVEFORMATEX* wf) {
    if (!wf) return false;
    if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && wf->wBitsPerSample == 32) return true;
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->wBitsPerSample == 32) {
        auto* wfe = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        return IsEqualGUID(wfe->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) != 0;
    }
    return false;
}

DWORD ExtractChannelMask(const WAVEFORMATEX* wf) {
    if (wf && wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
        wf->cbSize >= (sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX))) {
        auto* wfe = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        if (wfe->dwChannelMask != 0) return wfe->dwChannelMask;
    }
    if (!wf) return KSAUDIO_SPEAKER_STEREO;
    if (wf->nChannels == 1) return SPEAKER_FRONT_CENTER;
    if (wf->nChannels == 2) return KSAUDIO_SPEAKER_STEREO;
    if (wf->nChannels == 6) return KSAUDIO_SPEAKER_5POINT1_SURROUND;
    if (wf->nChannels == 8) return KSAUDIO_SPEAKER_7POINT1_SURROUND;
    return 0;
}

WAVEFORMATEXTENSIBLE MakeExtensibleFormat(DWORD sampleRate, WORD channels,
                                          WORD containerBits, WORD validBits,
                                          DWORD channelMask, const GUID& subFormat) {
    WAVEFORMATEXTENSIBLE wfe{};
    wfe.Format.wFormatTag      = WAVE_FORMAT_EXTENSIBLE;
    wfe.Format.nChannels       = channels;
    wfe.Format.nSamplesPerSec  = sampleRate;
    wfe.Format.wBitsPerSample  = containerBits;
    wfe.Format.nBlockAlign     = channels * (containerBits / 8);
    wfe.Format.nAvgBytesPerSec = sampleRate * wfe.Format.nBlockAlign;
    wfe.Format.cbSize          = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    wfe.Samples.wValidBitsPerSample = validBits;
    wfe.dwChannelMask          = channelMask;
    wfe.SubFormat              = subFormat;
    return wfe;
}

inline double ReadSampleAsDouble(const BYTE* data, UINT32 frameIdx, UINT32 chIdx, UINT32 totalCh, SampleFmt fmt) {
    size_t idx = static_cast<size_t>(frameIdx) * totalCh + chIdx;
    switch (fmt) {
        case SampleFmt::Float32:
            return static_cast<double>(reinterpret_cast<const float*>(data)[idx]);
        case SampleFmt::Int32:
        case SampleFmt::Int24In32:
            return static_cast<double>(reinterpret_cast<const int32_t*>(data)[idx]) / 2147483648.0;
        case SampleFmt::Int24Packed: {
            const uint8_t* p = data + idx * 3;
            int32_t v = static_cast<int32_t>(p[0]) |
                        (static_cast<int32_t>(p[1]) << 8) |
                        (static_cast<int32_t>(p[2]) << 16);
            if (v & 0x800000) v |= 0xFF000000;
            return static_cast<double>(v) / 8388608.0;
        }
        case SampleFmt::Int16:
            return static_cast<double>(reinterpret_cast<const int16_t*>(data)[idx]) / 32768.0;
    }
    return 0.0;
}

inline void WriteSampleFromDouble(BYTE* data, UINT32 frameIdx, UINT32 chIdx, UINT32 totalCh, SampleFmt fmt, double val) {
    size_t idx = static_cast<size_t>(frameIdx) * totalCh + chIdx;
    double clamped = std::clamp(val, -1.0, 1.0);
    switch (fmt) {
        case SampleFmt::Float32:
            reinterpret_cast<float*>(data)[idx] = static_cast<float>(clamped);
            break;
        case SampleFmt::Int32: {
            double scaled = clamped * 2147483647.0;
            int64_t v = std::llround(scaled);
            v = std::clamp<int64_t>(v, -2147483648LL, 2147483647LL);
            reinterpret_cast<int32_t*>(data)[idx] = static_cast<int32_t>(v);
            break;
        }
        case SampleFmt::Int24In32: {
            int32_t v = static_cast<int32_t>(std::llround(clamped * 8388607.0));
            v = std::clamp<int32_t>(v, -8388608, 8388607);
            reinterpret_cast<int32_t*>(data)[idx] = static_cast<int32_t>(static_cast<uint32_t>(v) << 8);
            break;
        }
        case SampleFmt::Int24Packed: {
            int32_t v = static_cast<int32_t>(std::llround(clamped * 8388607.0));
            v = std::clamp<int32_t>(v, -8388608, 8388607);
            uint8_t* p = data + idx * 3;
            p[0] = static_cast<uint8_t>(v & 0xFF);
            p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
            p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
            break;
        }
        case SampleFmt::Int16: {
            int32_t v = static_cast<int32_t>(std::llround(clamped * 32767.0));
            v = std::clamp<int32_t>(v, -32768, 32767);
            reinterpret_cast<int16_t*>(data)[idx] = static_cast<int16_t>(v);
            break;
        }
    }
}

// ============================================================================
// Logging Sink (Console in CLI mode, Edit Box in GUI mode)
// ============================================================================

static HWND g_hwndMain = nullptr;
static bool g_cliMode  = false;
static bool g_cliHidden = false;

void LogMsg(const std::wstring& msg) {
    if (g_cliMode) {
        if (!g_cliHidden) {
            std::wcout << msg << L"\n";
            std::wcout.flush();
        }
        return;
    }
    if (g_hwndMain && IsWindow(g_hwndMain)) {
        auto* copy = new std::wstring(msg);
        if (!PostMessageW(g_hwndMain, WM_APP_LOG, 0, reinterpret_cast<LPARAM>(copy))) {
            delete copy;
        }
    }
}

// ============================================================================
// Stream Initialization Helpers
// ============================================================================

HRESULT InitSharedStream(IMMDevice* dev, ComPtr<IAudioClient3>& client,
                         WAVEFORMATEX** outFmt, UINT32& usedPeriod, UINT32& bufFrames,
                         HANDLE hEvent, const wchar_t* label) {
    HRESULT hr = dev->Activate(__uuidof(IAudioClient3), CLSCTX_ALL, nullptr,
                               reinterpret_cast<void**>(client.Put()));
    if (FAILED(hr)) return hr;

    hr = client->GetMixFormat(outFmt);
    if (FAILED(hr)) return hr;

    if (!IsFloat32Format(*outFmt)) {
        LogMsg(std::wstring(L"[") + label + L"] Unexpected non-float32 mix format.");
        return E_FAIL;
    }

    UINT32 defPeriod = 0, fundPeriod = 0, minPeriod = 0, maxPeriod = 0;
    hr = client->GetSharedModeEnginePeriod(*outFmt, &defPeriod, &fundPeriod, &minPeriod, &maxPeriod);
    if (FAILED(hr)) return hr;

    usedPeriod = minPeriod;
    hr = client->InitializeSharedAudioStream(AUDCLNT_STREAMFLAGS_EVENTCALLBACK, usedPeriod, *outFmt, nullptr);
    if (FAILED(hr)) {
        usedPeriod = defPeriod;
        hr = client->InitializeSharedAudioStream(AUDCLNT_STREAMFLAGS_EVENTCALLBACK, usedPeriod, *outFmt, nullptr);
        if (FAILED(hr)) return hr;
    }

    hr = client->SetEventHandle(hEvent);
    if (FAILED(hr)) return hr;

    hr = client->GetBufferSize(&bufFrames);
    if (FAILED(hr)) return hr;

    double sr = static_cast<double>((*outFmt)->nSamplesPerSec);
    std::wostringstream oss;
    oss << L"[" << label << L"] " << (*outFmt)->nSamplesPerSec << L" Hz, "
        << (*outFmt)->nChannels << L" ch, float32 | period: " << usedPeriod << L" frames ("
        << std::fixed << std::setprecision(2) << (usedPeriod * 1000.0 / sr)
        << L" ms) | default: " << defPeriod << L" frames ("
        << (defPeriod * 1000.0 / sr) << L" ms) | buf: " << bufFrames << L" frames";
    LogMsg(oss.str());
    return S_OK;
}

HRESULT InitExclusiveStream(IMMDevice* dev, DWORD targetSampleRate, WORD targetChannels,
                            DWORD preferredMask, ComPtr<IAudioClient>& client,
                            UINT32& outChannels, SampleFmt& outSampleFmt,
                            UINT32& outPeriodFrames, UINT32& outBufFrames,
                            HANDLE hEvent, const wchar_t* label) {
    HRESULT hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                               reinterpret_cast<void**>(client.Put()));
    if (FAILED(hr)) return hr;

    struct Candidate {
        WORD containerBits;
        WORD validBits;
        GUID subFormat;
        SampleFmt fmt;
        const wchar_t* desc;
    };

    const Candidate candidates[] = {
        { 32, 24, KSDATAFORMAT_SUBTYPE_PCM,        SampleFmt::Int24In32,   L"24-in-32 PCM" },
        { 24, 24, KSDATAFORMAT_SUBTYPE_PCM,        SampleFmt::Int24Packed, L"24-bit PCM"   },
        { 32, 32, KSDATAFORMAT_SUBTYPE_PCM,        SampleFmt::Int32,       L"32-bit PCM"   },
        { 16, 16, KSDATAFORMAT_SUBTYPE_PCM,        SampleFmt::Int16,       L"16-bit PCM"   },
        { 32, 32, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT, SampleFmt::Float32,     L"32-bit float" }
    };

    std::vector<DWORD> masks;
    if (preferredMask != 0) masks.push_back(preferredMask);
    if (targetChannels == 6) {
        if (preferredMask != KSAUDIO_SPEAKER_5POINT1_SURROUND) masks.push_back(KSAUDIO_SPEAKER_5POINT1_SURROUND);
        if (preferredMask != KSAUDIO_SPEAKER_5POINT1)          masks.push_back(KSAUDIO_SPEAKER_5POINT1);
    } else if (targetChannels == 2) {
        if (preferredMask != KSAUDIO_SPEAKER_STEREO) masks.push_back(KSAUDIO_SPEAKER_STEREO);
    } else if (targetChannels == 8) {
        if (preferredMask != KSAUDIO_SPEAKER_7POINT1_SURROUND) masks.push_back(KSAUDIO_SPEAKER_7POINT1_SURROUND);
    }
    if (masks.empty()) masks.push_back(0);

    WAVEFORMATEXTENSIBLE chosen{};
    const wchar_t* chosenDesc = nullptr;
    bool found = false;

    for (DWORD mask : masks) {
        for (const auto& c : candidates) {
            WAVEFORMATEXTENSIBLE test = MakeExtensibleFormat(targetSampleRate, targetChannels,
                                                             c.containerBits, c.validBits, mask, c.subFormat);
            if (client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE,
                                          reinterpret_cast<const WAVEFORMATEX*>(&test), nullptr) == S_OK) {
                chosen = test;
                outSampleFmt = c.fmt;
                outChannels = targetChannels;
                chosenDesc = c.desc;
                found = true;
                break;
            }
        }
        if (found) break;
    }

    if (!found) {
        std::wostringstream oss;
        oss << L"[" << label << L"] No supported " << targetChannels
            << L" ch Exclusive format at " << targetSampleRate << L" Hz.";
        LogMsg(oss.str());
        return AUDCLNT_E_UNSUPPORTED_FORMAT;
    }

    REFERENCE_TIME defPeriod = 0, minPeriod = 0;
    hr = client->GetDevicePeriod(&defPeriod, &minPeriod);
    if (FAILED(hr)) return hr;

    REFERENCE_TIME hnsPeriod = (minPeriod > 0) ? minPeriod : defPeriod;

    hr = client->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE,
                            AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                            hnsPeriod, hnsPeriod,
                            reinterpret_cast<const WAVEFORMATEX*>(&chosen), nullptr);

    if (hr == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED) {
        UINT32 alignedFrames = 0;
        hr = client->GetBufferSize(&alignedFrames);
        if (FAILED(hr)) return hr;

        hnsPeriod = static_cast<REFERENCE_TIME>(
            (10000000.0 * static_cast<double>(alignedFrames) / static_cast<double>(targetSampleRate)) + 0.5
        );

        hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                           reinterpret_cast<void**>(client.Put()));
        if (FAILED(hr)) return hr;

        hr = client->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE,
                                AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                hnsPeriod, hnsPeriod,
                                reinterpret_cast<const WAVEFORMATEX*>(&chosen), nullptr);
    }

    if (FAILED(hr)) {
        std::wostringstream oss;
        oss << L"[" << label << L"] Exclusive Initialize failed (HRESULT 0x"
            << std::hex << std::uppercase << hr << L").";
        LogMsg(oss.str());
        return hr;
    }

    hr = client->SetEventHandle(hEvent);
    if (FAILED(hr)) return hr;

    hr = client->GetBufferSize(&outBufFrames);
    if (FAILED(hr)) return hr;

    outPeriodFrames = outBufFrames;
    double sr = static_cast<double>(targetSampleRate);
    std::wostringstream oss;
    oss << L"[" << label << L"] " << targetSampleRate << L" Hz, " << outChannels << L" ch, "
        << chosenDesc << L" | period: " << outPeriodFrames << L" frames ("
        << std::fixed << std::setprecision(2) << (outPeriodFrames * 1000.0 / sr)
        << L" ms) | driver min: " << (minPeriod / 10000.0)
        << L" ms | buf: " << outBufFrames << L" frames";
    LogMsg(oss.str());
    return S_OK;
}

// ============================================================================
// Passthrough Worker Thread Controller
// ============================================================================

class PassthroughEngine {
public:
    ~PassthroughEngine() { Stop(); }

    bool IsRunning() const { return m_running.load(); }

    void Start(const AppConfig& cfg) {
        Stop();
        {
            std::lock_guard<std::mutex> lk(m_cfgMutex);
            m_cfg = cfg;
        }
        m_stopRequested = false;
        m_dspDirty = false;
        m_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        m_running = true;
        NotifyState(true);
        m_worker = std::thread(&PassthroughEngine::WorkerLoop, this);
    }

    void Stop() {
        m_stopRequested = true;
        if (m_stopEvent) SetEvent(m_stopEvent);
        if (m_worker.joinable()) m_worker.join();
        if (m_stopEvent) {
            CloseHandle(m_stopEvent);
            m_stopEvent = nullptr;
        }
        m_running = false;
        NotifyState(false);
    }

    void UpdateDspLive(const AppConfig& cfg) {
        {
            std::lock_guard<std::mutex> lk(m_cfgMutex);
            m_cfg.dspEnabled   = cfg.dspEnabled;
            m_cfg.crossoverHz  = cfg.crossoverHz;
            m_cfg.subPreampDb  = cfg.subPreampDb;
            m_cfg.masterTrimDb = cfg.masterTrimDb;
            m_cfg.lrDelayMs    = cfg.lrDelayMs;
            m_cfg.subDelayMs   = cfg.subDelayMs;
            m_cfg.lrHsEnabled  = cfg.lrHsEnabled;
            m_cfg.lrHsFreqHz   = cfg.lrHsFreqHz;
            m_cfg.lrHsGainDb   = cfg.lrHsGainDb;
            m_cfg.lrEqFile     = cfg.lrEqFile;
            m_cfg.subEqFile    = cfg.subEqFile;
            m_cfg.wifiBufferMs = cfg.wifiBufferMs;
            m_cfg.wifiTrimDb   = cfg.wifiTrimDb;
            m_cfg.btBufferMs   = cfg.btBufferMs;
            m_cfg.btTrimDb     = cfg.btTrimDb;
        }
        m_udpReceiver.SetTargetBufferMs(cfg.wifiBufferMs);
        m_udpReceiver.SetTrimDb(cfg.wifiTrimDb);
        m_btReceiver.SetTargetBufferMs(cfg.btBufferMs);
        m_btReceiver.SetTrimDb(cfg.btTrimDb);
        m_dspDirty.store(true, std::memory_order_release);
    }

    void UpdateWifiLive(const AppConfig& cfg) {
        {
            std::lock_guard<std::mutex> lk(m_cfgMutex);
            m_cfg.wifiBufferMs = cfg.wifiBufferMs;
            m_cfg.wifiTrimDb   = cfg.wifiTrimDb;
            m_cfg.btBufferMs   = cfg.btBufferMs;
            m_cfg.btTrimDb     = cfg.btTrimDb;
        }
        m_udpReceiver.SetTargetBufferMs(cfg.wifiBufferMs);
        m_udpReceiver.SetTrimDb(cfg.wifiTrimDb);
        m_btReceiver.SetTargetBufferMs(cfg.btBufferMs);
        m_btReceiver.SetTrimDb(cfg.btTrimDb);

        InputSource src = GetActiveSource();
        if (src == InputSource::WifiUdp) {
            std::wostringstream oss;
            oss << L"[Wi-Fi UDP] Live updated | Target Buffer: " << std::fixed << std::setprecision(1)
                << cfg.wifiBufferMs << L" ms | Trim: " << cfg.wifiTrimDb << L" dB";
            LogMsg(oss.str());
        } else if (src == InputSource::BluetoothA2dp) {
            std::wostringstream oss;
            oss << L"[BT A2DP] Live updated | Target Buffer: " << std::fixed << std::setprecision(1)
                << cfg.btBufferMs << L" ms | Trim: " << cfg.btTrimDb << L" dB";
            LogMsg(oss.str());
        }
    }

    InputSource GetActiveSource() const {
        return static_cast<InputSource>(m_activeSource.load(std::memory_order_acquire));
    }

    bool IsWifiSession() const { return GetActiveSource() == InputSource::WifiUdp; }
    bool IsBtSession() const   { return GetActiveSource() == InputSource::BluetoothA2dp; }

    UdpTelemetry GetUdpTelemetry() const {
        if (!m_running.load(std::memory_order_acquire) || !IsWifiSession()) {
            return UdpTelemetry{};
        }
        return m_udpReceiver.GetTelemetry();
    }

    BtTelemetry GetBtTelemetry() const {
        if (!m_running.load(std::memory_order_acquire) || !IsBtSession()) {
            return BtTelemetry{};
        }
        return m_btReceiver.GetTelemetry();
    }

    void SendBtCommand(const char* cmd) {
        if (m_running.load(std::memory_order_acquire) && IsBtSession()) {
            m_btReceiver.SendCommand(cmd);
        }
    }

private:
    std::atomic<bool> m_running{ false };
    std::atomic<bool> m_stopRequested{ false };
    std::atomic<bool> m_dspDirty{ false };
    std::atomic<int>  m_activeSource{ static_cast<int>(InputSource::LineIn) };
    HANDLE m_stopEvent = nullptr;
    std::thread m_worker;
    std::mutex m_cfgMutex;
    AppConfig m_cfg;
    UdpReceiver m_udpReceiver;
    BtReceiver  m_btReceiver;

    void NotifyState(bool running) {
        if (!g_cliMode && g_hwndMain && IsWindow(g_hwndMain)) {
            PostMessageW(g_hwndMain, WM_APP_STATE, running ? 1 : 0, 0);
        }
    }

    void LogDspStatus(const DspProcessor& dsp, const AppConfig& cfg, UINT32 outCh) {
        if (!dsp.enabled) {
            std::wostringstream oss;
            oss << L"[DSP] Disabled (passthrough stereo -> FL/FR, "
                << (outCh > 2 ? outCh - 2 : 0) << L" channels zeroed for EAPO-XT).";
            LogMsg(oss.str());
            return;
        }
        std::wostringstream oss;
        oss << L"[DSP] Active | LR4 XO: " << std::fixed << std::setprecision(1) << cfg.crossoverHz
            << L" Hz | Sub Preamp: " << std::showpos << cfg.subPreampDb << L" dB" << std::noshowpos
            << L" | Trim: " << cfg.masterTrimDb << L" dB";
        if (cfg.lrHsEnabled) {
            oss << L" | LR HS: " << cfg.lrHsFreqHz << L" Hz (" << cfg.lrHsGainDb << L" dB)";
        }
        oss << L" | Delay LR: " << std::setprecision(2) << cfg.lrDelayMs << L" ms (" << dsp.lrDelaySamples
            << L" smp), Sub: " << cfg.subDelayMs << L" ms (" << dsp.subDelaySamples << L" smp)";
        oss << L" | EQ filters: LR=" << dsp.lrEqCount << L", Sub=" << dsp.subEqCount;
        LogMsg(oss.str());

        if (!cfg.lrEqFile.empty() && !dsp.lrFileLoaded) {
            LogMsg(L"[DSP] WARNING: Could not open LR EQ file: " + cfg.lrEqFile);
        }
        if (!cfg.subEqFile.empty() && !dsp.subFileLoaded) {
            LogMsg(L"[DSP] WARNING: Could not open Sub EQ file: " + cfg.subEqFile);
        }
        if (outCh < 4) {
            LogMsg(L"[DSP] WARNING: Output device only has " + std::to_wstring(outCh) +
                   L" ch; LFE channel (index 3) is unavailable.");
        }
    }

    void WorkerLoop() {
        HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(hrCom)) {
            LogMsg(L"COM initialization failed on audio thread.");
            m_running = false;
            NotifyState(false);
            return;
        }

        ComPtr<IMMDeviceEnumerator> enumerator;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                    __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(enumerator.Put())))) {
            LogMsg(L"Failed to create IMMDeviceEnumerator.");
            CoUninitialize();
            m_running = false;
            NotifyState(false);
            return;
        }

        while (!m_stopRequested) {
            AppConfig cfgCopy;
            {
                std::lock_guard<std::mutex> lk(m_cfgMutex);
                cfgCopy = m_cfg;
            }
            int rc = RunSession(enumerator.ptr, cfgCopy);
            if (rc == 0 || m_stopRequested) break;
            LogMsg(L"Retrying stream in 1.5 seconds...");
            WaitForSingleObject(m_stopEvent, 1500);
        }

        CoUninitialize();
        m_running = false;
        NotifyState(false);
    }

    int RunSession(IMMDeviceEnumerator* enumerator, const AppConfig& cfg) {
        const bool useWifi = (cfg.inputSource == InputSource::WifiUdp);
        const bool useBt   = (cfg.inputSource == InputSource::BluetoothA2dp);
        const bool useWasapiCap = (!useWifi && !useBt);
        m_activeSource.store(static_cast<int>(cfg.inputSource), std::memory_order_release);

        ComPtr<IMMDevice> capDev, renDev;
        std::wstring capName, renName;

        if (useWasapiCap) {
            if (FAILED(FindDevice(enumerator, eCapture, cfg.inDevice, capDev.Put(), capName))) {
                LogMsg(L"Capture device not found: " + cfg.inDevice);
                return 1;
            }
        }
        if (FAILED(FindDevice(enumerator, eRender, cfg.outDevice, renDev.Put(), renName))) {
            LogMsg(L"Render device not found: " + cfg.outDevice);
            return 1;
        }

        if (useWifi) {
            LogMsg(L"Input  : Wi-Fi Audio (UDP :" + std::to_wstring(cfg.udpPort) + L")");
        } else if (useBt) {
            LogMsg(L"Input  : Bluetooth A2DP (WinUSB LDAC / aptX HD)");
        } else {
            LogMsg(L"Capture: " + capName);
        }
        LogMsg(L"Render : " + renName);

        HANDLE hCapEvent = useWasapiCap ? CreateEventW(nullptr, FALSE, FALSE, nullptr) : nullptr;
        HANDLE hRenEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

        ComPtr<IAudioClient3> renClientShared;
        ComPtr<IAudioClient>  renClientExcl;
        IAudioClient* renBase = nullptr;

        ComPtr<IAudioClient3> capClientShared;
        ComPtr<IAudioClient>  capClientExcl;
        IAudioClient* capBase = nullptr;

        WAVEFORMATEX* renMixFmt = nullptr;
        WAVEFORMATEX* capFmtShared = nullptr;

        UINT32 renPeriod = 0, renBuf = 0, outCh = 2;
        UINT32 capPeriod = 0, capBuf = 0, inCh = 2;
        DWORD  sampleRate = 48000;
        SampleFmt renSampleFmt = SampleFmt::Float32;
        SampleFmt capSampleFmt = SampleFmt::Float32;
        bool renIsExclusive = false;

        auto cleanup = [&]() {
            if (useWifi) m_udpReceiver.Stop();
            if (useBt)   m_btReceiver.Stop();
            if (capBase) capBase->Stop();
            if (renBase) renBase->Stop();
            if (capFmtShared) CoTaskMemFree(capFmtShared);
            if (renMixFmt) CoTaskMemFree(renMixFmt);
            if (hCapEvent) CloseHandle(hCapEvent);
            if (hRenEvent) CloseHandle(hRenEvent);
            m_activeSource.store(static_cast<int>(InputSource::LineIn), std::memory_order_release);
        };

        // Probe render device mix format first to discover active Windows sample rate & channel layout
        {
            ComPtr<IAudioClient> probeClient;
            if (FAILED(renDev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                        reinterpret_cast<void**>(probeClient.Put()))) ||
                FAILED(probeClient->GetMixFormat(&renMixFmt))) {
                LogMsg(L"Failed to query render device mix format.");
                cleanup();
                return 2;
            }
            sampleRate = renMixFmt->nSamplesPerSec;
            outCh      = renMixFmt->nChannels;
        }

        // 1. Initialize Render Stream (Exclusive if requested, else Shared IAudioClient3)
        bool renReady = false;
        if (cfg.exclusiveOut) {
            DWORD mask = ExtractChannelMask(renMixFmt);
            if (SUCCEEDED(InitExclusiveStream(renDev.ptr, sampleRate, static_cast<WORD>(outCh), mask,
                                              renClientExcl, outCh, renSampleFmt, renPeriod, renBuf,
                                              hRenEvent, L"OUT-EXCL"))) {
                renBase = renClientExcl.ptr;
                renIsExclusive = true;
                renReady = true;
            } else {
                LogMsg(L"Exclusive output unavailable, falling back to Shared Mode...");
            }
        }

        if (!renReady) {
            CoTaskMemFree(renMixFmt);
            renMixFmt = nullptr;
            if (FAILED(InitSharedStream(renDev.ptr, renClientShared, &renMixFmt,
                                        renPeriod, renBuf, hRenEvent, L"OUT-SHARED"))) {
                cleanup();
                return 2;
            }
            sampleRate     = renMixFmt->nSamplesPerSec;
            outCh          = renMixFmt->nChannels;
            renSampleFmt   = SampleFmt::Float32;
            renBase        = renClientShared.ptr;
            renIsExclusive = false;
        }

        // 2. Initialize Input Source (Wi-Fi UDP or WASAPI Capture)
        ComPtr<IAudioCaptureClient>  capService;
        ComPtr<IAudioRenderClient>   renService;
        ComPtr<IAudioEndpointVolume> renEndpointVol;
        if (FAILED(renBase->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(renService.Put())))) {
            cleanup();
            return 4;
        }

        if (useWifi) {
            if (!m_udpReceiver.Start(cfg.udpPort, static_cast<double>(sampleRate),
                                     cfg.wifiBufferMs, cfg.wifiTrimDb, LogMsg)) {
                cleanup();
                return 6;
            }
        } else if (useBt) {
            renDev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                             reinterpret_cast<void**>(renEndpointVol.Put()));

            // Safe: renEndpointVol outlives m_btReceiver (cleanup() calls m_btReceiver.Stop() before RunSession returns)
            IAudioEndpointVolume* epVolRaw = renEndpointVol.ptr;
            BtReceiver::VolumeCallback volCb = nullptr;
            if (epVolRaw) {
                volCb = [epVolRaw](int vol0to127) -> bool {
                    float scalar = std::clamp(static_cast<float>(vol0to127) / 127.0f, 0.0f, 1.0f);
                    HRESULT hr1 = epVolRaw->SetMute(vol0to127 == 0 ? TRUE : FALSE, nullptr);
                    HRESULT hr2 = epVolRaw->SetMasterVolumeLevelScalar(scalar, nullptr);
                    return SUCCEEDED(hr1) && SUCCEEDED(hr2);
                };
            }

            if (!m_btReceiver.Start(GetExeDir(), static_cast<double>(sampleRate),
                                    cfg.btBufferMs, cfg.btTrimDb, cfg.btAutoConnect, LogMsg, std::move(volCb))) {
                cleanup();
                return 7;
            }
        } else {
            bool capReady = false;
            if (cfg.exclusiveIn) {
                if (SUCCEEDED(InitExclusiveStream(capDev.ptr, sampleRate, 2, KSAUDIO_SPEAKER_STEREO,
                                                  capClientExcl, inCh, capSampleFmt, capPeriod, capBuf,
                                                  hCapEvent, L"IN-EXCL"))) {
                    capBase = capClientExcl.ptr;
                    capReady = true;
                } else {
                    LogMsg(L"Exclusive capture unavailable, falling back to Shared Mode...");
                }
            }

            if (!capReady) {
                if (FAILED(InitSharedStream(capDev.ptr, capClientShared, &capFmtShared,
                                            capPeriod, capBuf, hCapEvent, L"IN-SHARED"))) {
                    cleanup();
                    return 2;
                }
                if (capFmtShared->nSamplesPerSec != sampleRate) {
                    std::wostringstream oss;
                    oss << L"Sample rate mismatch (" << capFmtShared->nSamplesPerSec
                        << L" Hz vs " << sampleRate << L" Hz). Match both in mmsys.cpl.";
                    LogMsg(oss.str());
                    cleanup();
                    return 3;
                }
                inCh         = capFmtShared->nChannels;
                capSampleFmt = SampleFmt::Float32;
                capBase      = capClientShared.ptr;
            }

            if (FAILED(capBase->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void**>(capService.Put())))) {
                cleanup();
                return 4;
            }
        }

        // Build DSP chain
        DspProcessor dsp;
        dsp.Build(cfg, static_cast<double>(sampleRate));
        LogDspStatus(dsp, cfg, outCh);

        if (!renIsExclusive && dsp.enabled) {
            LogMsg(L"[NOTE] Built-in DSP is active in Shared Output mode. Disable EAPO-XT on Speakers to avoid double EQ/crossover.");
        }

        StereoRingBuffer ring;
        size_t maxBacklogFrames = 0;
        size_t targetBacklogFrames = 0;
        if (useWasapiCap) {
            const UINT32 maxPeriod = std::max(capPeriod, renPeriod);
            ring.Init(std::max<size_t>(sampleRate / 4, maxPeriod * 16));
            // Pre-seed small cushion to avoid an initial underrun on first render tick
            for (UINT32 i = 0; i < capPeriod; ++i) ring.Push(0.0f, 0.0f);
            maxBacklogFrames    = maxPeriod * 3;
            targetBacklogFrames = maxPeriod + (maxPeriod / 2);
        }

        // Pre-fill initial buffer with silence before starting Exclusive Render
        if (renIsExclusive) {
            BYTE* initBuf = nullptr;
            if (SUCCEEDED(renService->GetBuffer(renBuf, &initBuf))) {
                renService->ReleaseBuffer(renBuf, AUDCLNT_BUFFERFLAGS_SILENT);
            }
        }

        DWORD taskIndex = 0;
        HANDLE hMmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);

        if ((useWasapiCap && FAILED(capBase->Start())) || FAILED(renBase->Start())) {
            LogMsg(L"Failed to start WASAPI streams.");
            if (hMmcss) AvRevertMmThreadCharacteristics(hMmcss);
            cleanup();
            return 5;
        }

        LogMsg(useWifi ? L"Wi-Fi UDP bridge running." : (useBt ? L"Bluetooth A2DP bridge running." : L"Passthrough running."));

        HANDLE waits[3] = { m_stopEvent, hRenEvent, hCapEvent };
        DWORD waitCount = useWasapiCap ? 3 : 2;
        HRESULT streamHr = S_OK;

        while (!m_stopRequested) {
            DWORD w = WaitForMultipleObjects(waitCount, waits, FALSE, 2000);
            if (w == WAIT_OBJECT_0 || m_stopRequested) break;

            // Hot-reload DSP if user clicked Reload DSP in GUI
            if (m_dspDirty.exchange(false, std::memory_order_acq_rel)) {
                AppConfig liveCfg;
                {
                    std::lock_guard<std::mutex> lk(m_cfgMutex);
                    liveCfg = m_cfg;
                }
                dsp.Build(liveCfg, static_cast<double>(sampleRate));
                LogDspStatus(dsp, liveCfg, outCh);
            }

            bool renEvt = (w == WAIT_OBJECT_0 + 1) || (WaitForSingleObject(hRenEvent, 0) == WAIT_OBJECT_0);

            if (useWasapiCap) {
                bool capEvt = (w == WAIT_OBJECT_0 + 2) || (WaitForSingleObject(hCapEvent, 0) == WAIT_OBJECT_0);
                // 1. Drain capture packets
                if (capEvt || !renIsExclusive) {
                    UINT32 packetLen = 0;
                    while (SUCCEEDED(streamHr = capService->GetNextPacketSize(&packetLen)) && packetLen > 0) {
                        BYTE* data = nullptr;
                        UINT32 numFrames = 0;
                        DWORD flags = 0;
                        streamHr = capService->GetBuffer(&data, &numFrames, &flags, nullptr, nullptr);
                        if (FAILED(streamHr)) break;

                        if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                            for (UINT32 i = 0; i < numFrames; ++i) ring.Push(0.0f, 0.0f);
                        } else {
                            for (UINT32 i = 0; i < numFrames; ++i) {
                                float l = static_cast<float>(ReadSampleAsDouble(data, i, 0, inCh, capSampleFmt));
                                float r = (inCh >= 2) ? static_cast<float>(ReadSampleAsDouble(data, i, 1, inCh, capSampleFmt)) : l;
                                ring.Push(l, r);
                            }
                        }
                        streamHr = capService->ReleaseBuffer(numFrames);
                        if (FAILED(streamHr)) break;
                    }
                    if (FAILED(streamHr)) break;
                }

                if (ring.count > maxBacklogFrames) {
                    ring.TrimTo(targetBacklogFrames);
                }
            }

            // 2. Write to render buffer
            UINT32 framesToWrite = 0;
            if (renIsExclusive) {
                if (renEvt) framesToWrite = renBuf;
            } else {
                UINT32 padding = 0;
                streamHr = renBase->GetCurrentPadding(&padding);
                if (FAILED(streamHr)) break;
                framesToWrite = (renBuf > padding) ? (renBuf - padding) : 0;
            }

            if (framesToWrite > 0) {
                BYTE* outData = nullptr;
                streamHr = renService->GetBuffer(framesToWrite, &outData);
                if (FAILED(streamHr)) break;

                size_t bytesPerSample = (renSampleFmt == SampleFmt::Int16) ? 2 :
                                        (renSampleFmt == SampleFmt::Int24Packed) ? 3 : 4;
                std::memset(outData, 0, static_cast<size_t>(framesToWrite) * outCh * bytesPerSample);

                for (UINT32 i = 0; i < framesToWrite; ++i) {
                    double inL = 0.0, inR = 0.0;
                    if (useWifi) {
                        m_udpReceiver.PullFrame(inL, inR);
                    } else if (useBt) {
                        m_btReceiver.PullFrame(inL, inR);
                    } else {
                        float inLf = 0.0f, inRf = 0.0f;
                        ring.Pop(inLf, inRf);
                        inL = static_cast<double>(inLf);
                        inR = static_cast<double>(inRf);
                    }

                    double outL = 0.0, outR = 0.0, outSub = 0.0;
                    dsp.ProcessFrame(inL, inR, outL, outR, outSub);

                    WriteSampleFromDouble(outData, i, 0, outCh, renSampleFmt, outL);
                    if (outCh >= 2) {
                        WriteSampleFromDouble(outData, i, 1, outCh, renSampleFmt, outR);
                    }
                    if (outCh >= 4 && dsp.enabled) {
                        // Standard 5.1 channel order: 0=FL, 1=FR, 2=FC, 3=LFE, 4=BL/SL, 5=BR/SR
                        WriteSampleFromDouble(outData, i, 3, outCh, renSampleFmt, outSub);
                    }
                }

                streamHr = renService->ReleaseBuffer(framesToWrite, 0);
                if (FAILED(streamHr)) break;
            }
        }

        if (hMmcss) AvRevertMmThreadCharacteristics(hMmcss);
        cleanup();

        if (FAILED(streamHr)) {
            std::wostringstream oss;
            oss << L"Stream interrupted (HRESULT 0x" << std::hex << std::uppercase << streamHr << L").";
            LogMsg(oss.str());
            return 10;
        }
        LogMsg(useWifi ? L"Wi-Fi UDP bridge stopped." : (useBt ? L"Bluetooth A2DP bridge stopped." : L"Passthrough stopped."));
        return 0;
    }
};

// ============================================================================
// Task Scheduler Auto-Start Helper
// ============================================================================

static int RunHiddenCommand(const std::wstring& cmdLine) {
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;

    PROCESS_INFORMATION pi{};
    std::wstring mutableCmd = cmdLine;
    if (!CreateProcessW(nullptr, mutableCmd.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        return -1;
    }
    WaitForSingleObject(pi.hProcess, 10000);
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return static_cast<int>(exitCode);
}

static std::wstring GetCurrentUserSidString() {
    HANDLE hToken = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hToken)) return L"";
    DWORD needed = 0;
    GetTokenInformation(hToken, TokenUser, nullptr, 0, &needed);
    std::vector<BYTE> buf(needed);
    std::wstring sidStr;
    if (needed > 0 && GetTokenInformation(hToken, TokenUser, buf.data(), needed, &needed)) {
        auto* tu = reinterpret_cast<TOKEN_USER*>(buf.data());
        LPWSTR s = nullptr;
        if (ConvertSidToStringSidW(tu->User.Sid, &s) && s) {
            sidStr = s;
            LocalFree(s);
        }
    }
    CloseHandle(hToken);
    return sidStr;
}

bool IsStartupTaskInstalled() {
    return RunHiddenCommand(L"schtasks.exe /Query /TN \"" + std::wstring(kTaskName) + L"\"") == 0;
}

bool InstallStartupTask(std::wstring& errOut) {
    std::wstring exePath = GetExePath();
    std::wstring exeDir  = GetExeDir();
    std::wstring userSid = GetCurrentUserSidString();

    wchar_t tempDir[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tempDir);
    std::wstring xmlPath = std::wstring(tempDir) + L"LineInPassthroughTask.xml";

    std::wostringstream xml;
    xml << L"<?xml version=\"1.0\" encoding=\"UTF-16\"?>\r\n"
        << L"<Task version=\"1.2\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">\r\n"
        << L"  <RegistrationInfo>\r\n"
        << L"    <Description>Low-latency Line-In to Speakers WASAPI Passthrough &amp; 2.1 DSP</Description>\r\n"
        << L"  </RegistrationInfo>\r\n"
        << L"  <Triggers>\r\n"
        << L"    <LogonTrigger>\r\n"
        << L"      <Enabled>true</Enabled>\r\n";
    if (!userSid.empty()) {
        xml << L"      <UserId>" << XmlEscape(userSid) << L"</UserId>\r\n";
    }
    xml << L"    </LogonTrigger>\r\n"
        << L"  </Triggers>\r\n"
        << L"  <Principals>\r\n"
        << L"    <Principal id=\"Author\">\r\n";
    if (!userSid.empty()) {
        xml << L"      <UserId>" << XmlEscape(userSid) << L"</UserId>\r\n";
    }
    xml << L"      <LogonType>InteractiveToken</LogonType>\r\n"
        << L"      <RunLevel>LeastPrivilege</RunLevel>\r\n"
        << L"    </Principal>\r\n"
        << L"  </Principals>\r\n"
        << L"  <Settings>\r\n"
        << L"    <MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>\r\n"
        << L"    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>\r\n"
        << L"    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>\r\n"
        << L"    <AllowHardTerminate>true</AllowHardTerminate>\r\n"
        << L"    <StartWhenAvailable>true</StartWhenAvailable>\r\n"
        << L"    <RunOnlyIfNetworkAvailable>false</RunOnlyIfNetworkAvailable>\r\n"
        << L"    <IdleSettings>\r\n"
        << L"      <StopOnIdleEnd>false</StopOnIdleEnd>\r\n"
        << L"      <RestartOnIdle>false</RestartOnIdle>\r\n"
        << L"    </IdleSettings>\r\n"
        << L"    <AllowStartOnDemand>true</AllowStartOnDemand>\r\n"
        << L"    <Enabled>true</Enabled>\r\n"
        << L"    <Hidden>false</Hidden>\r\n"
        << L"    <RunOnlyIfIdle>false</RunOnlyIfIdle>\r\n"
        << L"    <WakeToRun>false</WakeToRun>\r\n"
        << L"    <ExecutionTimeLimit>PT0S</ExecutionTimeLimit>\r\n"
        << L"    <Priority>4</Priority>\r\n"
        << L"  </Settings>\r\n"
        << L"  <Actions Context=\"Author\">\r\n"
        << L"    <Exec>\r\n"
        << L"      <Command>" << XmlEscape(exePath) << L"</Command>\r\n"
        << L"      <Arguments>--tray</Arguments>\r\n"
        << L"      <WorkingDirectory>" << XmlEscape(exeDir) << L"</WorkingDirectory>\r\n"
        << L"    </Exec>\r\n"
        << L"  </Actions>\r\n"
        << L"</Task>\r\n";

    // Write UTF-16LE with BOM
    HANDLE hFile = CreateFileW(xmlPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        errOut = L"Could not create temporary Task Scheduler XML file.";
        return false;
    }
    std::wstring content = xml.str();
    WORD bom = 0xFEFF;
    DWORD written = 0;
    WriteFile(hFile, &bom, sizeof(bom), &written, nullptr);
    WriteFile(hFile, content.data(), static_cast<DWORD>(content.size() * sizeof(wchar_t)), &written, nullptr);
    CloseHandle(hFile);

    std::wstring cmd = L"schtasks.exe /Create /F /TN \"" + std::wstring(kTaskName) +
                       L"\" /XML \"" + xmlPath + L"\"";
    int rc = RunHiddenCommand(cmd);
    DeleteFileW(xmlPath.c_str());

    if (rc != 0) {
        errOut = L"schtasks /Create failed (exit code " + std::to_wstring(rc) + L"). Try running as Administrator.";
        return false;
    }
    return true;
}

bool RemoveStartupTask(std::wstring& errOut) {
    int rc = RunHiddenCommand(L"schtasks.exe /Delete /F /TN \"" + std::wstring(kTaskName) + L"\"");
    if (rc != 0) {
        errOut = L"schtasks /Delete failed (exit code " + std::to_wstring(rc) + L").";
        return false;
    }
    return true;
}

// ============================================================================
// GDI+ Rounded Path Helper & Theme Colors (Mockup Palette)
// ============================================================================

static void AddRoundedRectPath(Gdiplus::GraphicsPath& path, Gdiplus::REAL x, Gdiplus::REAL y,
                               Gdiplus::REAL w, Gdiplus::REAL h, Gdiplus::REAL r) {
    Gdiplus::REAL d = r * 2.0f;
    if (d > w) d = w;
    if (d > h) d = h;
    path.AddArc(x, y, d, d, 180.0f, 90.0f);
    path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

static void FillAndStrokeRoundRect(Gdiplus::Graphics& g, Gdiplus::REAL x, Gdiplus::REAL y,
                                   Gdiplus::REAL w, Gdiplus::REAL h, Gdiplus::REAL r,
                                   Gdiplus::Color fillCol, Gdiplus::Color borderCol, Gdiplus::REAL penW = 1.0f) {
    Gdiplus::GraphicsPath path;
    AddRoundedRectPath(path, x, y, w, h, r);
    Gdiplus::SolidBrush br(fillCol);
    g.FillPath(&br, &path);
    if (borderCol.GetAlpha() > 0 && penW > 0.0f) {
        Gdiplus::Pen pen(borderCol, penW);
        g.DrawPath(&pen, &path);
    }
}

// ============================================================================
// Win32 GUI Application State & Layout (GPU-Z / Mockup GDI+ Theme)
// ============================================================================

struct TelemetryPillData {
    std::wstring state     = L"Stopped";
    std::wstring codec     = L"PCM 16-bit (UDP)";
    std::wstring bufFill   = L"-";
    std::wstring drift     = L"-";
    std::wstring btVol     = L"-";
    std::wstring gap       = L"-";
    std::wstring lostLate  = L"0 / 0";
    std::wstring underruns = L"0";
    std::wstring overruns  = L"0";
    std::wstring rate      = L"-";
    bool stateActive       = false;
    bool codecActive       = false;
    bool underrunAlert     = false;
    bool overrunAlert      = false;
    bool lostAlert         = false;

    bool operator==(const TelemetryPillData& o) const {
        return state == o.state && codec == o.codec && bufFill == o.bufFill &&
               drift == o.drift && btVol == o.btVol && gap == o.gap &&
               lostLate == o.lostLate && underruns == o.underruns &&
               overruns == o.overruns && rate == o.rate &&
               stateActive == o.stateActive && codecActive == o.codecActive &&
               underrunAlert == o.underrunAlert && overrunAlert == o.overrunAlert &&
               lostAlert == o.lostAlert;
    }
    bool operator!=(const TelemetryPillData& o) const { return !(*this == o); }
};

static LRESULT CALLBACK ComboSubclassProc(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);

struct GuiApp {
    HINSTANCE hInst = nullptr;
    HWND hwnd = nullptr;
    HFONT hFont = nullptr;
    HFONT hBoldFont = nullptr;
    HFONT hTitleFont = nullptr;
    HFONT hSubFont = nullptr;
    HFONT hMonoFont = nullptr;
    HFONT hIconFont = nullptr;
    HFONT hIconFontLg = nullptr;
    HBRUSH hBrushBg = nullptr;
    HBRUSH hBrushCard = nullptr;
    HBRUSH hBrushStatusBar = nullptr;
    HBRUSH hBrushDisabledEdit = nullptr;
    int dpi = 96;
    int activeTab = 0;
    int hoverTab = -1;
    HWND hoverCtrl = nullptr;
    bool btPlayingUi = false;
    std::wstring statusTipText = L"Ready  |  Hover over any button or field for details.";
    std::wstring nowPlayingText = L"(Bluetooth A2DP inactive)";
    int marqueeOffsetPx = 0;
    int marqueeDir = 1;       // +1 scrolling left, -1 scrolling right
    int marqueePauseTicks = 30;
    bool marqueeActive = false;
    TelemetryPillData telem;

    HICON hIconRunLg  = nullptr;
    HICON hIconStopLg = nullptr;
    HICON hIconRunSm  = nullptr;
    HICON hIconStopSm = nullptr;

    struct RoundedEditFrame {
        HWND hwnd = nullptr;
        int tabPage = -1;
        int x = 0, y = 0, w = 0, h = 0;
    };

    std::vector<HWND> tabCtrls[3];
    std::vector<HWND> cardCtrls;
    std::vector<RoundedEditFrame> editFrames;
    std::unordered_map<int, bool> customChecked;

    NOTIFYICONDATAW nid{};
    bool trayAdded = false;
    bool taskInstalled = false;

    AppConfig cfg;
    PassthroughEngine engine;

    int S(int px) const { return MulDiv(px, dpi, 96); }

    HWND Ctrl(int id) const { return GetDlgItem(hwnd, id); }

    bool IsCardChild(HWND c) const {
        for (HWND h : cardCtrls) {
            if (h == c) return true;
        }
        return false;
    }

    std::wstring GetEditText(int id) const {
        HWND h = Ctrl(id);
        int len = GetWindowTextLengthW(h);
        if (len <= 0) return L"";
        std::wstring s(static_cast<size_t>(len), L'\0');
        GetWindowTextW(h, s.data(), len + 1);
        return s;
    }

    bool IsCustomCheckId(int id) const {
        switch (id) {
            case IDC_CHK_EXCL_IN:
            case IDC_CHK_EXCL_OUT:
            case IDC_CHK_DSP_EN:
            case IDC_CHK_LR_HS:
            case IDC_CHK_CLOSE_TRAY:
                return true;
            default:
                return false;
        }
    }

    bool IsCustomRadioId(int id) const {
        return id == IDC_RAD_SRC_LINEIN || id == IDC_RAD_SRC_WIFI || id == IDC_RAD_SRC_BT;
    }

    bool IsChecked(int id) const {
        if (IsCustomCheckId(id) || IsCustomRadioId(id)) {
            auto it = customChecked.find(id);
            return (it != customChecked.end()) ? it->second : false;
        }
        return SendMessageW(Ctrl(id), BM_GETCHECK, 0, 0) == BST_CHECKED;
    }

    void SetChecked(int id, bool v) {
        if (IsCustomCheckId(id) || IsCustomRadioId(id)) {
            customChecked[id] = v;
            HWND h = Ctrl(id);
            if (h) InvalidateRect(h, nullptr, FALSE);
            return;
        }
        SendMessageW(Ctrl(id), BM_SETCHECK, v ? BST_CHECKED : BST_UNCHECKED, 0);
    }

    bool IsOwnerDrawButtonId(int id) const {
        if (IsCustomCheckId(id) || IsCustomRadioId(id)) return true;
        switch (id) {
            case IDC_BTN_START_STOP:
            case IDC_BTN_SAVE:
            case IDC_BTN_TRAY:
            case IDC_BTN_CLOSE_APP:
            case IDC_BTN_THEME:
            case IDC_BTN_REFRESH:
            case IDC_BTN_APPLY_WIFI:
            case IDC_BTN_BT_CONNECT:
            case IDC_BTN_BT_PREV:
            case IDC_BTN_BT_PLAYPAUSE:
            case IDC_BTN_BT_NEXT:
            case IDC_BTN_BROWSE_LR:
            case IDC_BTN_CLEAR_LR:
            case IDC_BTN_BROWSE_SUB:
            case IDC_BTN_CLEAR_SUB:
            case IDC_BTN_RELOAD_DSP:
            case IDC_BTN_TASK:
                return true;
            default:
                return false;
        }
    }

    RECT GetTabRect(int idx) const {
        const int widths[3] = { 138, 128, 132 };
        int x = 14;
        for (int i = 0; i < idx; ++i) x += widths[i] + 6;
        int topY = (idx == activeTab) ? 83 : 86;
        return RECT{ S(x), S(topY), S(x + widths[idx]), S(114) };
    }

    int HitTestTab(int mx, int my) const {
        POINT pt{ mx, my };
        for (int i = 0; i < 3; ++i) {
            RECT r = GetTabRect(i);
            if (PtInRect(&r, pt)) return i;
        }
        return -1;
    }

    const wchar_t* GetControlTooltip(int id) const {
        switch (id) {
            case IDC_RAD_SRC_LINEIN:   return L"Input Source: Capture analog/digital Line-In via WASAPI.";
            case IDC_RAD_SRC_WIFI:     return L"Input Source: Receive low-latency 48 kHz lossless PCM over Wi-Fi UDP (CTLT).";
            case IDC_RAD_SRC_BT:       return L"Input Source: Receive Bluetooth A2DP (LDAC / aptX HD) via WinUSB Intel AX211.";
            case IDC_CB_INPUT:         return L"Capture Device: Select active Windows recording endpoint for WASAPI Line-In.";
            case IDC_BTN_REFRESH:      return L"Refresh: Re-scan active Windows WASAPI capture and playback endpoints.";
            case IDC_CB_OUTPUT:        return L"Output Device: Select target playback DAC / Speakers (5.1 recommended for 2.1 DSP).";
            case IDC_CHK_EXCL_IN:      return L"Exclusive Capture: Bypass Windows capture mixer for lowest (~3 ms) Line-In latency.";
            case IDC_CHK_EXCL_OUT:     return L"Exclusive Output: Bit-perfect 24-bit output (~3 ms); bypasses Windows mixer & EAPO.";
            case IDC_ED_UDP_PORT:      return L"UDP Port (1024-65535): Local port listening for Android Cutlat UDP packets (default 9090).";
            case IDC_ED_WIFI_BUF:      return L"Jitter Buffer (ms): Cushion absorbing wireless jitter (15-80 ms Wi-Fi, 10-100 ms BT).";
            case IDC_ED_WIFI_TRIM:     return L"Input Trim (-60 to +12 dB): 64-bit gain applied before 2.1 DSP (saved per wireless mode).";
            case IDC_BTN_APPLY_WIFI:   return L"Apply Live: Immediately apply Buffer & Input Trim (autofills clamped bounds).";
            case IDC_BTN_BT_CONNECT:   return L"Bluetooth Connect: Manually reconnect A2DP stream to the last paired phone.";
            case IDC_BTN_BT_PREV:      return L"Previous Track: Send AVRCP Previous Track command to your phone.";
            case IDC_BTN_BT_PLAYPAUSE: return btPlayingUi ? L"Pause: Send AVRCP Pause command to your phone." : L"Play: Send AVRCP Play command to your phone.";
            case IDC_BTN_BT_NEXT:      return L"Next Track: Send AVRCP Next Track command to your phone.";
            case IDC_ED_BT_TRACK:      return L"Now Playing: Live track artist & title received from phone over AVRCP.";
            case IDC_CHK_DSP_EN:       return L"Enable 2.1 DSP: 64-bit Linkwitz-Riley 4th-order crossover, EAPO EQ, and channel delays.";
            case IDC_ED_XO_HZ:         return L"Crossover (20-20000 Hz): LR4 High-Pass on FL/FR and Low-Pass on LFE (default 80 Hz).";
            case IDC_ED_SUB_PREAMP:    return L"Sub Preamp (-60 to +24 dB): Dedicated gain for the LFE / subwoofer channel.";
            case IDC_ED_MASTER_TRIM:   return L"Master Trim (-60 to +24 dB): Overall headroom gain before the 2.1 DSP chain.";
            case IDC_ED_LR_DELAY:      return L"LR Delay (0-200 ms): Time-alignment delay for Front Left & Right speakers.";
            case IDC_ED_SUB_DELAY:     return L"Sub Delay (0-200 ms): Time-alignment delay for the LFE / subwoofer channel.";
            case IDC_CHK_LR_HS:        return L"LR High-Shelf: Optional high-frequency shelf filter applied to FL & FR.";
            case IDC_ED_LR_HS_FREQ:    return L"High-Shelf Freq (20-20000 Hz): Corner frequency for the LR high-shelf filter.";
            case IDC_ED_LR_HS_GAIN:    return L"High-Shelf Gain (-60 to +24 dB): Boost or cut above the high-shelf frequency.";
            case IDC_ED_LR_EQ:         return L"LR EQ File: Path to Equalizer APO / REW calibration .txt for FL & FR.";
            case IDC_BTN_BROWSE_LR:    return L"Browse LR EQ: Select an EAPO / REW .txt calibration file for FL & FR.";
            case IDC_BTN_CLEAR_LR:     return L"Clear LR EQ: Remove the LR calibration EQ file path.";
            case IDC_ED_SUB_EQ:        return L"Sub EQ File: Path to Equalizer APO / REW calibration .txt for LFE / Sub.";
            case IDC_BTN_BROWSE_SUB:   return L"Browse Sub EQ: Select an EAPO / REW .txt calibration file for LFE / Sub.";
            case IDC_BTN_CLEAR_SUB:    return L"Clear Sub EQ: Remove the Sub calibration EQ file path.";
            case IDC_BTN_RELOAD_DSP:   return L"Apply / Reload DSP Live: Hot-reload all DSP, crossover, delay, and EQ settings.";
            case IDC_BTN_TASK:         return taskInstalled ? L"Remove Startup Task: Delete the Windows Task Scheduler logon auto-start entry."
                                                            : L"Install Startup Task: Register logon auto-start (--tray, no 72h limit).";
            case IDC_BTN_START_STOP:   return engine.IsRunning() ? L"Stop: Stop active audio bridge and release WASAPI / wireless receiver."
                                                                 : L"Start: Launch audio bridge with the selected input source and output DAC.";
            case IDC_BTN_SAVE:         return L"Save Settings: Write all current audio, wireless, and DSP settings to INI.";
            case IDC_BTN_TRAY:         return L"Hide to Tray: Minimize window to the Windows system tray (audio keeps running).";
            case IDC_BTN_THEME:        return g_dark ? L"Light Mode: Switch the interface to the light theme."
                                                     : L"Dark Mode: Switch the interface to the dark theme.";
            case IDC_BTN_CLOSE_APP:    return L"Close: Hide to tray if running (with Close to tray enabled) or exit Cutlat.";
            case IDC_CHK_CLOSE_TRAY:   return L"Close to Tray: Clicking Close hides to tray while running instead of exiting.";
            case IDC_ED_LOG:           return L"Session Log: Live diagnostic output from WASAPI, Wi-Fi UDP, and Bluetooth A2DP.";
            default:                   return L"Ready  |  Hover over any button or field for details.";
        }
    }

    void SetStatusTip(const std::wstring& tip) {
        if (tip == statusTipText) return;
        statusTipText = tip;
        RECT rc{ 0, S(590), S(560), S(618) };
        InvalidateRect(hwnd, &rc, FALSE);
    }

    const wchar_t* HitTestCustomTooltip(POINT pt) const {
        // Tab strip tooltips
        int tabHit = HitTestTab(pt.x, pt.y);
        if (tabHit == 0) return L"Audio & Bridge: Select input/output devices, wireless settings, and live telemetry.";
        if (tabHit == 1) return L"2.1 DSP & EQ: Configure 64-bit LR4 crossover, delays, high-shelf, and EAPO EQ files.";
        if (tabHit == 2) return L"Log & Startup: Manage Windows logon auto-start and inspect the live session log.";

        if (activeTab == 0) {
            // Now Playing marquee pill
            RECT npRc{ S(196), S(303), S(532), S(327) };
            if (PtInRect(&npRc, pt)) return L"Now Playing: Live track artist & title received from phone over AVRCP.";

            // Telemetry pill rows (2 columns x 5 rows)
            struct PillHit { RECT r; const wchar_t* tip; };
            const PillHit pills[] = {
                { { S(26),  S(386), S(272), S(408) }, L"Link State: Current wireless receiver state (Listening / Ready / Buffering / Streaming)." },
                { { S(286), S(386), S(532), S(408) }, L"Codec: Active Bluetooth codec & live bitrate, or Wi-Fi UDP PCM format." },
                { { S(26),  S(412), S(272), S(434) }, L"Buffer Fill: Current jitter buffer level vs. target buffer in milliseconds." },
                { { S(286), S(412), S(532), S(434) }, L"Clock Drift: Adaptive Hermite resampler PI drift correction in parts-per-million." },
                { { S(26),  S(438), S(272), S(460) }, L"BT Volume: Live AVRCP Absolute Volume (0-100%) applied in 64-bit DSP." },
                { { S(286), S(438), S(532), S(460) }, L"Arrival Gap (Wi-Fi): Average / p99 / max UDP packet inter-arrival time in ms." },
                { { S(26),  S(464), S(272), S(486) }, L"Lost / Late (Wi-Fi): Dropped or out-of-window UDP packets since stream start." },
                { { S(286), S(464), S(532), S(486) }, L"Underruns (U): Times buffer emptied during playback (target: 0; raise Buffer if climbing)." },
                { { S(26),  S(490), S(272), S(512) }, L"Overruns (O): Times buffer exceeded max cap and trimmed excess frames (target: 0)." },
                { { S(286), S(490), S(532), S(512) }, L"Source Rate: Incoming audio sample rate (48000 Hz matches Windows 1:1)." }
            };
            for (const auto& p : pills) {
                if (PtInRect(&p.r, pt)) return p.tip;
            }
        }
        return nullptr;
    }

    void UpdateHoverFromCursor() {
        POINT pt{};
        GetCursorPos(&pt);
        ScreenToClient(hwnd, &pt);

        HWND hit = ChildWindowFromPointEx(hwnd, pt, CWP_SKIPINVISIBLE);
        if (hit == hwnd) hit = nullptr;

        if (hit != hoverCtrl) {
            HWND prev = hoverCtrl;
            hoverCtrl = hit;
            if (prev && IsWindow(prev) && IsOwnerDrawButtonId(GetDlgCtrlID(prev))) {
                InvalidateRect(prev, nullptr, FALSE);
            }
            if (hit && IsWindow(hit) && IsOwnerDrawButtonId(GetDlgCtrlID(hit))) {
                InvalidateRect(hit, nullptr, FALSE);
            }
        }

        if (hit && IsWindow(hit)) {
            int id = GetDlgCtrlID(hit);
            if (id != 0) {
                SetStatusTip(GetControlTooltip(id));
                return;
            }
        }

        const wchar_t* customTip = HitTestCustomTooltip(pt);
        SetStatusTip(customTip ? customTip : L"Ready  |  Hover over any button or field for details.");
    }

    void ClearHoverState() {
        if (hoverCtrl && IsWindow(hoverCtrl) && IsOwnerDrawButtonId(GetDlgCtrlID(hoverCtrl))) {
            HWND prev = hoverCtrl;
            hoverCtrl = nullptr;
            InvalidateRect(prev, nullptr, FALSE);
        } else {
            hoverCtrl = nullptr;
        }
        SetStatusTip(L"Ready  |  Hover over any button or field for details.");
    }

    void DrawCustomToggle(const DRAWITEMSTRUCT* dis) const {
        HDC hdc = dis->hDC;
        RECT rc = dis->rcItem;
        int id = static_cast<int>(dis->CtlID);
        bool disabled = (dis->itemState & ODS_DISABLED) != 0;
        bool hovered  = (!disabled && dis->hwndItem == hoverCtrl);
        bool checked  = IsChecked(id);
        bool isRadio  = IsCustomRadioId(id);

        Gdiplus::Graphics g(hdc);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

        Gdiplus::Color parentBg = IsCardChild(dis->hwndItem)
            ? TC(255, 255, 255)
            : TC(244, 246, 248);
        Gdiplus::SolidBrush parentBr(parentBg);
        g.FillRectangle(&parentBr, rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top);

        float boxSz = static_cast<float>(S(15));
        float bx = static_cast<float>(rc.left + S(1));
        float by = (rc.top + rc.bottom - boxSz) * 0.5f;

        Gdiplus::Color greenFill = disabled ? TC(168, 198, 132) : TC(118, 185, 0);
        Gdiplus::Color unchkBdr  = disabled ? TC(198, 204, 210)
                                 : (hovered ? TC(118, 185, 0) : TC(152, 164, 176));

        if (isRadio) {
            Gdiplus::SolidBrush whiteBr(TC(255, 255, 255));
            g.FillEllipse(&whiteBr, bx, by, boxSz, boxSz);
            Gdiplus::Pen ringPen(checked ? greenFill : unchkBdr, checked ? 1.8f : 1.3f);
            g.DrawEllipse(&ringPen, bx + 0.5f, by + 0.5f, boxSz - 1.0f, boxSz - 1.0f);
            if (checked) {
                float dotSz = boxSz * 0.46f;
                float dx = bx + (boxSz - dotSz) * 0.5f;
                float dy = by + (boxSz - dotSz) * 0.5f;
                Gdiplus::SolidBrush dotBr(greenFill);
                g.FillEllipse(&dotBr, dx, dy, dotSz, dotSz);
            }
        } else {
            if (checked) {
                FillAndStrokeRoundRect(g, bx, by, boxSz, boxSz, static_cast<Gdiplus::REAL>(S(3)),
                                       greenFill, greenFill, 1.0f);
                Gdiplus::Pen chkPen(Gdiplus::Color(255, 255, 255, 255), 1.9f);
                chkPen.SetStartCap(Gdiplus::LineCapRound);
                chkPen.SetEndCap(Gdiplus::LineCapRound);
                chkPen.SetLineJoin(Gdiplus::LineJoinRound);
                Gdiplus::PointF pts[3] = {
                    { bx + boxSz * 0.22f, by + boxSz * 0.52f },
                    { bx + boxSz * 0.43f, by + boxSz * 0.74f },
                    { bx + boxSz * 0.78f, by + boxSz * 0.28f }
                };
                g.DrawLines(&chkPen, pts, 3);
            } else {
                FillAndStrokeRoundRect(g, bx + 0.5f, by + 0.5f, boxSz - 1.0f, boxSz - 1.0f,
                                       static_cast<Gdiplus::REAL>(S(3)),
                                       TC(255, 255, 255), unchkBdr, 1.3f);
            }
        }

        wchar_t label[128] = {};
        GetWindowTextW(dis->hwndItem, label, 128);
        RECT txtRc{ rc.left + S(21), rc.top, rc.right, rc.bottom };
        HFONT useF = hFont;
        HGDIOBJ oldF = SelectObject(hdc, useF);
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, disabled ? TR(144, 152, 160) : TR(28, 36, 44));
        DrawTextW(hdc, label, -1, &txtRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(hdc, oldF);
    }

    void DrawStyledButton(const DRAWITEMSTRUCT* dis) const {
        if (!dis) return;
        int id = static_cast<int>(dis->CtlID);
        if (IsCustomCheckId(id) || IsCustomRadioId(id)) {
            DrawCustomToggle(dis);
            return;
        }

        HDC hdc = dis->hDC;
        RECT rc = dis->rcItem;

        bool disabled = (dis->itemState & ODS_DISABLED) != 0;
        bool pressed  = (dis->itemState & ODS_SELECTED) != 0;
        bool hovered  = (!disabled && dis->hwndItem == hoverCtrl);

        Gdiplus::Graphics g(hdc);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

        // Paint parent background behind rounded corners
        Gdiplus::Color parentBg = IsCardChild(dis->hwndItem)
            ? TC(255, 255, 255)
            : TC(244, 246, 248);
        Gdiplus::SolidBrush parentBr(parentBg);
        g.FillRectangle(&parentBr, rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top);

        // Button theme colors (matching mockups)
        Gdiplus::Color fillCol = TC(255, 255, 255);
        Gdiplus::Color borderCol = TC(198, 206, 214);
        COLORREF glyphColor = TR(78, 130, 0);

        switch (id) {
            case IDC_BTN_START_STOP:
                if (engine.IsRunning()) {
                    glyphColor = TR(196, 43, 28);
                    fillCol   = TC(253, 240, 238);
                    borderCol = TC(224, 150, 140);
                } else {
                    glyphColor = TR(78, 130, 0);
                    fillCol   = TC(244, 250, 236);
                    borderCol = TC(162, 201, 108);
                }
                break;
            case IDC_BTN_SAVE:
            case IDC_BTN_TRAY:
            case IDC_BTN_THEME:
                glyphColor = TR(78, 130, 0);
                fillCol   = TC(246, 250, 240);
                borderCol = TC(174, 206, 128);
                break;
            case IDC_BTN_CLOSE_APP:
                glyphColor = TR(36, 44, 52);
                fillCol   = TC(255, 255, 255);
                borderCol = TC(196, 204, 212);
                break;
            case IDC_BTN_REFRESH:
                glyphColor = TR(68, 114, 14);
                break;
            case IDC_BTN_APPLY_WIFI:
            case IDC_BTN_RELOAD_DSP:
                glyphColor = TR(78, 130, 0);
                fillCol   = TC(242, 249, 232);
                borderCol = TC(162, 201, 108);
                break;
            case IDC_BTN_BT_CONNECT:
            case IDC_BTN_BT_PREV:
            case IDC_BTN_BT_PLAYPAUSE:
            case IDC_BTN_BT_NEXT:
                glyphColor = TR(60, 98, 16);
                break;
            case IDC_BTN_BROWSE_LR:
            case IDC_BTN_BROWSE_SUB:
                glyphColor = TR(92, 140, 20);
                fillCol   = TC(242, 249, 232);
                borderCol = TC(168, 202, 120);
                break;
            case IDC_BTN_CLEAR_LR:
            case IDC_BTN_CLEAR_SUB:
                glyphColor = TR(196, 77, 41);
                fillCol   = TC(253, 240, 235);
                borderCol = TC(228, 160, 136);
                break;
            case IDC_BTN_TASK:
                glyphColor = taskInstalled ? TR(196, 43, 28) : TR(78, 130, 0);
                fillCol   = TC(255, 255, 255);
                borderCol = TC(186, 198, 208);
                break;
            default:
                break;
        }

        if (disabled) {
            fillCol    = TC(243, 245, 247);
            borderCol  = TC(214, 220, 226);
            glyphColor = TR(166, 174, 182);
        } else if (pressed) {
            fillCol    = TC(226, 240, 206);
            borderCol  = TC(102, 160, 0);
        } else if (hovered) {
            fillCol    = TC(236, 246, 222);
            borderCol  = TC(118, 185, 0);
        }

        FillAndStrokeRoundRect(g,
            static_cast<Gdiplus::REAL>(rc.left) + 0.5f,
            static_cast<Gdiplus::REAL>(rc.top) + 0.5f,
            static_cast<Gdiplus::REAL>(rc.right - rc.left) - 1.0f,
            static_cast<Gdiplus::REAL>(rc.bottom - rc.top) - 1.0f,
            static_cast<Gdiplus::REAL>(S(5)),
            fillCol, borderCol, 1.0f);

        RECT textRc = rc;
        if (pressed) OffsetRect(&textRc, 0, 1);

        Gdiplus::Color icCol(255, GetRValue(glyphColor), GetGValue(glyphColor), GetBValue(glyphColor));
        Gdiplus::SolidBrush icBr(icCol);
        Gdiplus::Pen icPen(icCol, 1.6f);
        icPen.SetStartCap(Gdiplus::LineCapRound);
        icPen.SetEndCap(Gdiplus::LineCapRound);
        icPen.SetLineJoin(Gdiplus::LineJoinRound);

        float cx = (textRc.left + textRc.right) * 0.5f;
        float cy = (textRc.top + textRc.bottom) * 0.5f;

        if (id == IDC_BTN_START_STOP) {
            if (engine.IsRunning()) {
                float sz = static_cast<float>(S(11));
                FillAndStrokeRoundRect(g, cx - sz * 0.5f, cy - sz * 0.5f, sz, sz, 1.5f, icCol, icCol, 0.0f);
            } else {
                float r = static_cast<float>(S(6));
                Gdiplus::PointF tri[3] = {
                    { cx - r * 0.7f, cy - r },
                    { cx + r * 0.95f, cy },
                    { cx - r * 0.7f, cy + r }
                };
                g.FillPolygon(&icBr, tri, 3);
            }
        } else if (id == IDC_BTN_SAVE) {
            // Crisp GDI+ vector Floppy Disk
            float sz = static_cast<float>(S(14));
            float x0 = cx - sz * 0.5f, y0 = cy - sz * 0.5f;
            Gdiplus::PointF body[5] = {
                { x0, y0 }, { x0 + sz - 3.5f, y0 }, { x0 + sz, y0 + 3.5f },
                { x0 + sz, y0 + sz }, { x0, y0 + sz }
            };
            g.FillPolygon(&icBr, body, 5);
            Gdiplus::SolidBrush cutBr(fillCol);
            g.FillRectangle(&cutBr, x0 + 3.0f, y0 + 1.0f, sz - 7.5f, 4.5f);
            g.FillRectangle(&cutBr, x0 + 2.8f, y0 + sz - 5.8f, sz - 5.6f, 4.8f);
        } else if (id == IDC_BTN_TRAY) {
            // Crisp GDI+ vector Down Arrow
            float h = static_cast<float>(S(12));
            g.DrawLine(&icPen, cx, cy - h * 0.5f, cx, cy + h * 0.45f);
            Gdiplus::PointF chev[3] = {
                { cx - 4.2f, cy + 1.0f }, { cx, cy + h * 0.48f }, { cx + 4.2f, cy + 1.0f }
            };
            g.DrawLines(&icPen, chev, 3);
        } else if (id == IDC_BTN_REFRESH) {
            // Crisp GDI+ vector Circular Refresh Arrow
            float r = static_cast<float>(S(5));
            g.DrawArc(&icPen, cx - r, cy - r, r * 2.0f, r * 2.0f, -35.0f, 295.0f);
            Gdiplus::PointF head[3] = {
                { cx + r - 3.0f, cy - r + 0.5f },
                { cx + r + 1.0f, cy - r + 2.2f },
                { cx + r - 0.5f, cy - r - 2.2f }
            };
            g.FillPolygon(&icBr, head, 3);
        } else if (id == IDC_BTN_APPLY_WIFI || id == IDC_BTN_RELOAD_DSP) {
            // Crisp GDI+ vector Checkmark
            Gdiplus::Pen chkPen(icCol, 2.0f);
            chkPen.SetStartCap(Gdiplus::LineCapRound);
            chkPen.SetEndCap(Gdiplus::LineCapRound);
            chkPen.SetLineJoin(Gdiplus::LineJoinRound);
            Gdiplus::PointF pts[3] = {
                { cx - 4.8f, cy + 0.4f }, { cx - 1.2f, cy + 4.2f }, { cx + 5.4f, cy - 4.2f }
            };
            g.DrawLines(&chkPen, pts, 3);
        } else if (id == IDC_BTN_CLEAR_LR || id == IDC_BTN_CLEAR_SUB) {
            // Crisp GDI+ vector X
            float r = static_cast<float>(S(4));
            Gdiplus::Pen xPen(icCol, 1.8f);
            xPen.SetStartCap(Gdiplus::LineCapRound);
            xPen.SetEndCap(Gdiplus::LineCapRound);
            g.DrawLine(&xPen, cx - r, cy - r, cx + r, cy + r);
            g.DrawLine(&xPen, cx + r, cy - r, cx - r, cy + r);
        } else if (id == IDC_BTN_BT_CONNECT) {
            // Crisp GDI+ vector Bluetooth Rune + optically centered "BT" text
            float bx = cx - static_cast<float>(S(10));
            float bh = static_cast<float>(S(5));
            Gdiplus::Pen btPen(icCol, 1.35f);
            btPen.SetLineJoin(Gdiplus::LineJoinRound);
            Gdiplus::PointF rune[6] = {
                { bx - 2.6f, cy - bh * 0.55f },
                { bx + 2.6f, cy + bh * 0.55f },
                { bx,        cy + bh },
                { bx,        cy - bh },
                { bx + 2.6f, cy - bh * 0.55f },
                { bx - 2.6f, cy + bh * 0.55f }
            };
            g.DrawLines(&btPen, rune, 6);

            SetBkMode(hdc, TRANSPARENT);
            SetTextColor(hdc, glyphColor);
            HGDIOBJ oldF = SelectObject(hdc, hBoldFont);
            RECT lblRc{ static_cast<int>(bx + S(6)), textRc.top + S(1), textRc.right - S(2), textRc.bottom + S(1) };
            DrawTextW(hdc, L"BT", -1, &lblRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            SelectObject(hdc, oldF);
        } else if (id == IDC_BTN_BT_PREV || id == IDC_BTN_BT_NEXT || id == IDC_BTN_BT_PLAYPAUSE) {
            float h = static_cast<float>(S(9));
            if (id == IDC_BTN_BT_PLAYPAUSE) {
                if (btPlayingUi) {
                    float bw = static_cast<float>(S(3));
                    float gap = static_cast<float>(S(3));
                    g.FillRectangle(&icBr, cx - bw - gap * 0.5f, cy - h * 0.5f, bw, h);
                    g.FillRectangle(&icBr, cx + gap * 0.5f,      cy - h * 0.5f, bw, h);
                } else {
                    float r = static_cast<float>(S(5));
                    Gdiplus::PointF tri[3] = {
                        { cx - r * 0.65f, cy - r },
                        { cx + r * 0.9f,  cy },
                        { cx - r * 0.65f, cy + r }
                    };
                    g.FillPolygon(&icBr, tri, 3);
                }
            } else if (id == IDC_BTN_BT_PREV) {
                float barW = static_cast<float>(S(2));
                float triW = static_cast<float>(S(6));
                float leftX = cx - (barW + triW + 1.0f) * 0.5f;
                g.FillRectangle(&icBr, leftX, cy - h * 0.5f, barW, h);
                Gdiplus::PointF tri[3] = {
                    { leftX + barW + 1.0f,        cy },
                    { leftX + barW + 1.0f + triW, cy - h * 0.5f },
                    { leftX + barW + 1.0f + triW, cy + h * 0.5f }
                };
                g.FillPolygon(&icBr, tri, 3);
            } else {
                float barW = static_cast<float>(S(2));
                float triW = static_cast<float>(S(6));
                float leftX = cx - (barW + triW + 1.0f) * 0.5f;
                Gdiplus::PointF tri[3] = {
                    { leftX,        cy - h * 0.5f },
                    { leftX + triW, cy },
                    { leftX,        cy + h * 0.5f }
                };
                g.FillPolygon(&icBr, tri, 3);
                g.FillRectangle(&icBr, leftX + triW + 1.0f, cy - h * 0.5f, barW, h);
            }
        } else if (id == IDC_BTN_BROWSE_LR || id == IDC_BTN_BROWSE_SUB) {
            // Crisp GDI+ filled green folder icon matching mockup
            float fw = static_cast<float>(S(15));
            float fh = static_cast<float>(S(10));
            float fx = cx - fw * 0.5f;
            float fy = cy - fh * 0.5f + 1.0f;
            Gdiplus::PointF pts[6] = {
                { fx, fy - 2.2f },
                { fx + fw * 0.40f, fy - 2.2f },
                { fx + fw * 0.50f, fy },
                { fx + fw, fy },
                { fx + fw, fy + fh },
                { fx, fy + fh }
            };
            g.FillPolygon(&icBr, pts, 6);
            Gdiplus::SolidBrush tabHi(Gdiplus::Color(70, 255, 255, 255));
            g.FillRectangle(&tabHi, fx + 1.5f, fy + 2.0f, fw - 3.0f, 1.5f);
        } else if (id == IDC_BTN_TASK) {
            if (!taskInstalled) {
                // Crisp GDI+ Clock icon
                float r = static_cast<float>(S(6));
                g.DrawEllipse(&icPen, cx - r, cy - r, r * 2.0f, r * 2.0f);
                g.DrawLine(&icPen, cx, cy, cx, cy - r * 0.58f);
                g.DrawLine(&icPen, cx, cy, cx + r * 0.48f, cy + r * 0.2f);
            } else {
                // Crisp GDI+ Trash Can icon
                float tw = static_cast<float>(S(10));
                float th = static_cast<float>(S(11));
                g.DrawLine(&icPen, cx - tw * 0.65f, cy - th * 0.35f, cx + tw * 0.65f, cy - th * 0.35f);
                g.DrawRectangle(&icPen, cx - tw * 0.45f, cy - th * 0.35f, tw * 0.9f, th * 0.85f);
                g.DrawLine(&icPen, cx - tw * 0.2f, cy - th * 0.55f, cx + tw * 0.2f, cy - th * 0.55f);
            }
        } else if (id == IDC_BTN_THEME) {
            if (g_dark) {
                // Sun (click for light mode)
                float r = static_cast<float>(S(3)) + 1.2f;
                g.FillEllipse(&icBr, cx - r, cy - r, r * 2.0f, r * 2.0f);
                for (int k = 0; k < 8; ++k) {
                    float a = k * 0.78539816f;
                    float c0 = std::cos(a), s0 = std::sin(a);
                    g.DrawLine(&icPen, cx + c0 * (r + 2.2f), cy + s0 * (r + 2.2f),
                                       cx + c0 * (r + 4.6f), cy + s0 * (r + 4.6f));
                }
            } else {
                // Crescent moon (click for dark mode)
                float r = static_cast<float>(S(6));
                g.FillEllipse(&icBr, cx - r, cy - r, r * 2.0f, r * 2.0f);
                Gdiplus::SolidBrush cutBr(fillCol);
                g.FillEllipse(&cutBr, cx - r + r * 0.7f, cy - r - r * 0.25f, r * 1.75f, r * 1.75f);
            }
        } else if (id == IDC_BTN_CLOSE_APP) {
            SetBkMode(hdc, TRANSPARENT);
            SetTextColor(hdc, glyphColor);
            HGDIOBJ oldF = SelectObject(hdc, hFont);
            DrawTextW(hdc, L"Close", -1, &textRc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            SelectObject(hdc, oldF);
        }
    }

    void DrawTelemetryPill(Gdiplus::Graphics& g, HDC hdc, int x, int y, int w, int h,
                           const std::wstring& label, const std::wstring& value,
                           Gdiplus::Color fillCol, Gdiplus::Color borderCol, COLORREF valTextCol) const {
        RECT lblRc{ S(x), S(y), S(x + 92), S(y + h) };
        HGDIOBJ oldF = SelectObject(hdc, hFont);
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, TR(34, 42, 50));
        DrawTextW(hdc, label.c_str(), -1, &lblRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

        int px = x + 94;
        int pw = w - 94;
        FillAndStrokeRoundRect(g,
            static_cast<Gdiplus::REAL>(S(px)) + 0.5f,
            static_cast<Gdiplus::REAL>(S(y)) + 0.5f,
            static_cast<Gdiplus::REAL>(S(pw)) - 1.0f,
            static_cast<Gdiplus::REAL>(S(h)) - 1.0f,
            static_cast<Gdiplus::REAL>(S(5)),
            fillCol, borderCol, 1.0f);

        RECT valRc{ S(px + 6), S(y), S(px + pw - 6), S(y + h) };
        SetTextColor(hdc, valTextCol);
        SelectObject(hdc, hBoldFont);
        DrawTextW(hdc, value.c_str(), -1, &valRc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
        SelectObject(hdc, oldF);
    }

    void DrawSectionCard(Gdiplus::Graphics& g, HDC hdc, int x, int y, int w, int h, const wchar_t* title) const {
        FillAndStrokeRoundRect(g,
            static_cast<Gdiplus::REAL>(S(x)) + 0.5f,
            static_cast<Gdiplus::REAL>(S(y)) + 0.5f,
            static_cast<Gdiplus::REAL>(S(w)) - 1.0f,
            static_cast<Gdiplus::REAL>(S(h)) - 1.0f,
            static_cast<Gdiplus::REAL>(S(6)),
            TC(255, 255, 255),
            TC(212, 220, 228),
            1.0f);

        if (title && title[0]) {
            // Vertical #76B900 green accent bar + bold title (exact mockup style)
            Gdiplus::SolidBrush barBr(TC(118, 185, 0));
            g.FillRectangle(&barBr, S(x + 12), S(y + 10), S(3), S(14));

            RECT trc{ S(x + 21), S(y + 8), S(x + w - 12), S(y + 26) };
            HGDIOBJ oldF = SelectObject(hdc, hBoldFont);
            SetBkMode(hdc, TRANSPARENT);
            SetTextColor(hdc, TR(24, 32, 40));
            DrawTextW(hdc, title, -1, &trc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            SelectObject(hdc, oldF);
        }
    }

    void PaintWindow(HDC screenHdc, const RECT& dirtyRc) const {
        RECT client{};
        GetClientRect(hwnd, &client);
        int cw = client.right - client.left;
        int ch = client.bottom - client.top;
        if (cw <= 0 || ch <= 0) return;

        // Off-screen double buffer eliminates all 1 Hz telemetry & tab-switch flicker
        HDC hdc = CreateCompatibleDC(screenHdc);
        HBITMAP hBmp = CreateCompatibleBitmap(screenHdc, cw, ch);
        HGDIOBJ oldBmp = SelectObject(hdc, hBmp);

        Gdiplus::Graphics g(hdc);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

        // 1. Soft off-white body background (#F4F6F8)
        Gdiplus::SolidBrush bodyBr(TC(244, 246, 248));
        g.FillRectangle(&bodyBr, 0, 0, cw, ch);

        // 2. Taller Dark Forest-Olive Header Banner (y: 0..76)
        {
            Gdiplus::LinearGradientBrush hdrBr(
                Gdiplus::Point(0, 0), Gdiplus::Point(cw, S(76)),
                Gdiplus::Color(255, 24, 38, 22),
                Gdiplus::Color(255, 38, 59, 32)
            );
            g.FillRectangle(&hdrBr, 0, 0, cw, S(76));

            // App Icon (42x42 centered vertically at y=17)
            HICON hHdrIcon = engine.IsRunning() ? hIconRunLg : hIconStopLg;
            if (hHdrIcon) {
                DrawIconEx(hdc, S(16), S(17), hHdrIcon, S(42), S(42), 0, nullptr, DI_NORMAL);
            }

            // Title + Subtitle centered vertically with icon
            SetBkMode(hdc, TRANSPARENT);
            HGDIOBJ oldF = SelectObject(hdc, hTitleFont);
            SetTextColor(hdc, RGB(255, 255, 255));
            RECT titleRc{ S(68), S(16), S(426), S(40) };
            DrawTextW(hdc, L"Cutlat Audio Bridge & 2.1 DSP", -1, &titleRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

            SelectObject(hdc, hSubFont);
            SetTextColor(hdc, RGB(188, 208, 182));
            RECT subRc{ S(68), S(41), S(430), S(59) };
            DrawTextW(hdc, L"WASAPI Line-In  |  Wi-Fi UDP PCM  |  WinUSB LDAC / aptX HD", -1, &subRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

            // Right-side Lime-Green Status Pill Badge (centered vertically in 76px header)
            const wchar_t* badgeTxt = L"STOPPED";
            Gdiplus::Color pillFill(255, 118, 185, 0);
            Gdiplus::Color pillBorder(255, 146, 212, 32);
            if (engine.IsRunning()) {
                InputSource src = engine.GetActiveSource();
                badgeTxt = (src == InputSource::BluetoothA2dp) ? L"BT A2DP" :
                           (src == InputSource::WifiUdp)       ? L"WI-FI UDP" :
                                                                 L"LINE-IN";
                pillFill   = Gdiplus::Color(255, 96, 168, 0);
                pillBorder = Gdiplus::Color(255, 156, 224, 52);
            }
            FillAndStrokeRoundRect(g,
                static_cast<Gdiplus::REAL>(S(440)),
                static_cast<Gdiplus::REAL>(S(22)),
                static_cast<Gdiplus::REAL>(S(106)),
                static_cast<Gdiplus::REAL>(S(32)),
                static_cast<Gdiplus::REAL>(S(6)),
                pillFill, pillBorder, 1.0f);

            // Exact optical centering for uppercase status badge
            SelectObject(hdc, hBoldFont);
            SetTextColor(hdc, RGB(255, 255, 255));
            RECT badgeRc{ S(440), S(23), S(546), S(54) };
            DrawTextW(hdc, badgeTxt, -1, &badgeRc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            SelectObject(hdc, oldF);
        }

        // 3. Custom Rounded Tab Strip (y: 76..114) with clean clipping
        {
            Gdiplus::SolidBrush stripBr(TC(232, 237, 241));
            g.FillRectangle(&stripBr, 0, S(76), cw, S(38));

            Gdiplus::Pen linePen(TC(206, 214, 222), 1.0f);
            g.DrawLine(&linePen, 0, S(114), cw, S(114));

            const wchar_t* tabLabels[3] = { L"Audio & Bridge", L"2.1 DSP & EQ", L"Log & Startup" };

            for (int i = 0; i < 3; ++i) {
                RECT tr = GetTabRect(i);
                bool isActive = (i == activeTab);
                bool isHover  = (i == hoverTab && !isActive);

                Gdiplus::Color tFill = isActive
                    ? TC(244, 246, 248)
                    : (isHover ? TC(238, 242, 246) : TC(226, 232, 237));
                Gdiplus::Color tBorder = isActive
                    ? TC(202, 210, 218)
                    : TC(210, 218, 225);

                g.SetClip(Gdiplus::Rect(tr.left, tr.top, tr.right - tr.left, (isActive ? S(115) : S(114)) - tr.top));
                FillAndStrokeRoundRect(g,
                    static_cast<Gdiplus::REAL>(tr.left) + 0.5f,
                    static_cast<Gdiplus::REAL>(tr.top) + 0.5f,
                    static_cast<Gdiplus::REAL>(tr.right - tr.left) - 1.0f,
                    static_cast<Gdiplus::REAL>(tr.bottom - tr.top) + static_cast<Gdiplus::REAL>(S(8)),
                    static_cast<Gdiplus::REAL>(S(6)),
                    tFill, tBorder, 1.0f);
                g.ResetClip();

                if (isActive) {
                    Gdiplus::SolidBrush mergeBr(TC(244, 246, 248));
                    g.FillRectangle(&mergeBr, tr.left + 1, S(113), (tr.right - tr.left) - 2, S(3));
                    Gdiplus::SolidBrush topBarBr(TC(118, 185, 0));
                    g.FillRectangle(&topBarBr, tr.left + S(5), tr.top, (tr.right - tr.left) - S(10), S(3));
                }

                SetBkMode(hdc, TRANSPARENT);
                COLORREF col = isActive ? TR(78, 130, 0) : TR(56, 66, 76);
                SetTextColor(hdc, col);
                Gdiplus::Color vCol(255, GetRValue(col), GetGValue(col), GetBValue(col));
                Gdiplus::Pen vPen(vCol, 1.45f);
                vPen.SetStartCap(Gdiplus::LineCapRound);
                vPen.SetEndCap(Gdiplus::LineCapRound);
                vPen.SetLineJoin(Gdiplus::LineJoinRound);
                Gdiplus::SolidBrush vBr(vCol);

                float icx = static_cast<float>(tr.left + S(19));
                float icy = static_cast<float>(tr.top + (tr.bottom - tr.top) / 2 + S(1));

                if (i == 0) {
                    // Crisp GDI+ Vector Headphones
                    float r = static_cast<float>(S(5));
                    g.DrawArc(&vPen, icx - r, icy - r - 1.0f, r * 2.0f, r * 2.0f, 180.0f, 180.0f);
                    FillAndStrokeRoundRect(g, icx - r - 1.2f, icy - 0.5f, 3.2f, 5.5f, 1.2f, vCol, vCol, 0.0f);
                    FillAndStrokeRoundRect(g, icx + r - 2.0f, icy - 0.5f, 3.2f, 5.5f, 1.2f, vCol, vCol, 0.0f);
                } else if (i == 1) {
                    // Crisp GDI+ Vector Waveform Pulse (matching mockup)
                    Gdiplus::PointF wpts[7] = {
                        { icx - 7.0f, icy },
                        { icx - 4.2f, icy },
                        { icx - 2.2f, icy - 5.2f },
                        { icx + 0.4f, icy + 5.2f },
                        { icx + 2.8f, icy - 3.0f },
                        { icx + 4.6f, icy },
                        { icx + 7.0f, icy }
                    };
                    g.DrawLines(&vPen, wpts, 7);
                } else {
                    // Crisp GDI+ Vector Document / Log
                    float dx = icx - 5.5f, dy = icy - 6.5f;
                    g.DrawRectangle(&vPen, dx, dy, 11.0f, 13.0f);
                    g.DrawLine(&vPen, dx + 2.5f, dy + 4.0f,  dx + 8.5f, dy + 4.0f);
                    g.DrawLine(&vPen, dx + 2.5f, dy + 7.0f,  dx + 8.5f, dy + 7.0f);
                    g.DrawLine(&vPen, dx + 2.5f, dy + 10.0f, dx + 6.5f, dy + 10.0f);
                }

                RECT txRc{ tr.left + S(31), tr.top + S(2), tr.right - S(6), tr.bottom };
                HGDIOBJ oldF = SelectObject(hdc, isActive ? hBoldFont : hFont);
                DrawTextW(hdc, tabLabels[i], -1, &txRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                SelectObject(hdc, oldF);
            }
        }

        // 4. Tab-Specific Rounded Cards, Marquee Now Playing & Telemetry Pills
        if (activeTab == 0) {
            DrawSectionCard(g, hdc, 14, 124, 532, 217, L"INPUT SOURCE & BRIDGE");
            DrawSectionCard(g, hdc, 14, 349, 532, 189, L"LIVE TELEMETRY (1 HZ)");

            // Custom GDI+ Now Playing Marquee Pill (x: 196..532, y: 303..327)
            {
                FillAndStrokeRoundRect(g,
                    static_cast<Gdiplus::REAL>(S(196)) + 0.5f,
                    static_cast<Gdiplus::REAL>(S(303)) + 0.5f,
                    static_cast<Gdiplus::REAL>(S(336)) - 1.0f,
                    static_cast<Gdiplus::REAL>(S(24)) - 1.0f,
                    static_cast<Gdiplus::REAL>(S(5)),
                    TC(240, 243, 246),
                    TC(208, 216, 224),
                    1.0f);

                RECT clipRc{ S(204), S(304), S(526), S(326) };
                HRGN hClip = CreateRectRgnIndirect(&clipRc);
                SelectClipRgn(hdc, hClip);

                HGDIOBJ oldF = SelectObject(hdc, hFont);
                SetBkMode(hdc, TRANSPARENT);
                SetTextColor(hdc, engine.IsBtSession() ? TR(28, 36, 44) : TR(110, 120, 130));
                RECT txtRc{ clipRc.left - marqueeOffsetPx, clipRc.top, clipRc.right + S(2000), clipRc.bottom };
                DrawTextW(hdc, nowPlayingText.c_str(), -1, &txtRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                SelectObject(hdc, oldF);

                SelectClipRgn(hdc, nullptr);
                DeleteObject(hClip);
            }

            Gdiplus::Color stateFill = telem.stateActive
                ? TC(230, 244, 215)
                : TC(253, 240, 213);
            Gdiplus::Color stateBdr = telem.stateActive
                ? TC(167, 209, 122)
                : TC(229, 195, 132);
            COLORREF stateTxt = telem.stateActive ? TR(46, 107, 0) : TR(138, 90, 0);

            Gdiplus::Color codecFill = TC(230, 244, 215);
            Gdiplus::Color codecBdr = TC(167, 209, 122);
            COLORREF codecTxt = TR(46, 107, 0);

            Gdiplus::Color grayFill = TC(236, 240, 243);
            Gdiplus::Color grayBdr = TC(211, 219, 226);
            COLORREF darkTxt  = TR(34, 42, 51);
            COLORREF okGreen  = TR(46, 125, 50);
            COLORREF errRed   = TR(196, 43, 28);

            // 2-Column GPU-Z Sensor Pill Grid
            DrawTelemetryPill(g, hdc,  26, 386, 246, 22, L"Link State",    telem.state,     stateFill, stateBdr, stateTxt);
            DrawTelemetryPill(g, hdc, 286, 386, 248, 22, L"Codec",         telem.codec,     codecFill, codecBdr, codecTxt);

            DrawTelemetryPill(g, hdc,  26, 412, 246, 22, L"Buffer Fill",   telem.bufFill,   grayFill,  grayBdr,  darkTxt);
            DrawTelemetryPill(g, hdc, 286, 412, 248, 22, L"Clock Drift",   telem.drift,     grayFill,  grayBdr,  darkTxt);

            DrawTelemetryPill(g, hdc,  26, 438, 246, 22, L"BT Volume",     telem.btVol,     grayFill,  grayBdr,  darkTxt);
            DrawTelemetryPill(g, hdc, 286, 438, 248, 22, L"Arrival Gap",   telem.gap,       grayFill,  grayBdr,  darkTxt);

            DrawTelemetryPill(g, hdc,  26, 464, 246, 22, L"Lost / Late",   telem.lostLate,  grayFill,  grayBdr,  telem.lostAlert ? errRed : okGreen);
            DrawTelemetryPill(g, hdc, 286, 464, 248, 22, L"Underruns (U)", telem.underruns, grayFill,  grayBdr,  telem.underrunAlert ? errRed : okGreen);

            DrawTelemetryPill(g, hdc,  26, 490, 246, 22, L"Overruns (O)",  telem.overruns,  grayFill,  grayBdr,  telem.overrunAlert ? errRed : okGreen);
            DrawTelemetryPill(g, hdc, 286, 490, 248, 22, L"Source Rate",   telem.rate,      grayFill,  grayBdr,  darkTxt);

            // Subtle Target note matching mockup
            RECT noteRc{ S(28), S(516), S(532), S(534) };
            HGDIOBJ oldF = SelectObject(hdc, hSubFont);
            SetBkMode(hdc, TRANSPARENT);
            SetTextColor(hdc, TR(96, 108, 118));
            DrawTextW(hdc, L"Target: Keep Underruns (U) and Overruns (O) at 0 during steady playback.", -1, &noteRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            SelectObject(hdc, oldF);
        } else if (activeTab == 1) {
            DrawSectionCard(g, hdc, 14, 124, 532,  92, L"BUILT-IN 2.1 DSP");
            DrawSectionCard(g, hdc, 14, 224, 532, 112, L"CROSSOVER, GAIN & ALIGNMENT");
            DrawSectionCard(g, hdc, 14, 344, 532,  74, L"LR HIGH-SHELF");
            DrawSectionCard(g, hdc, 14, 426, 532, 112, L"EAPO / REW CALIBRATION EQ FILES");
        } else if (activeTab == 2) {
            DrawSectionCard(g, hdc, 14, 124, 532, 414, L"WINDOWS AUTO-START & SESSION LOG");
        }

        // Paint crisp rounded borders around all borderless EDIT boxes on active tab
        HWND focusedWnd = GetFocus();
        for (const auto& ef : editFrames) {
            if (ef.tabPage != activeTab) continue;
            bool en = IsWindowEnabled(ef.hwnd) != FALSE;
            bool foc = (ef.hwnd == focusedWnd);
            Gdiplus::Color fillCol = en ? TC(255, 255, 255) : TC(242, 245, 248);
            Gdiplus::Color bdrCol  = foc ? TC(118, 185, 0) : TC(198, 206, 214);
            FillAndStrokeRoundRect(g,
                static_cast<Gdiplus::REAL>(S(ef.x)) + 0.5f,
                static_cast<Gdiplus::REAL>(S(ef.y)) + 0.5f,
                static_cast<Gdiplus::REAL>(S(ef.w)) - 1.0f,
                static_cast<Gdiplus::REAL>(S(ef.h)) - 1.0f,
                static_cast<Gdiplus::REAL>(S(5)),
                fillCol, bdrCol, foc ? 1.4f : 1.0f);
        }

        // 5. Bottom Status Tip Bar (y: 576..604)
        {
            Gdiplus::SolidBrush sbBr(TC(232, 237, 241));
            g.FillRectangle(&sbBr, 0, S(590), cw, ch - S(590));
            Gdiplus::Pen topPen(TC(206, 214, 222), 1.0f);
            g.DrawLine(&topPen, 0, S(590), cw, S(590));

            // Right-aligned version label after a thin vertical separator
            RECT verRc{ cw - S(14) - S(78), S(591), cw - S(14), ch };
            int sepX = verRc.left - S(10);
            g.DrawLine(&topPen, sepX, S(597), sepX, ch - S(7));

            RECT tipRc{ S(14), S(591), sepX - S(10), ch };
            HGDIOBJ oldF = SelectObject(hdc, hFont);
            SetBkMode(hdc, TRANSPARENT);
            SetTextColor(hdc, TR(44, 54, 64));
            DrawTextW(hdc, statusTipText.c_str(), -1, &tipRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
            SetTextColor(hdc, TR(96, 108, 118));
            DrawTextW(hdc, L"Cutlat v2.5", -1, &verRc, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            SelectObject(hdc, oldF);
        }

        // Blit only the dirty region atomically to screen (zero flicker!)
        int bx = dirtyRc.left;
        int by = dirtyRc.top;
        int bw = dirtyRc.right - dirtyRc.left;
        int bh = dirtyRc.bottom - dirtyRc.top;
        if (bw > 0 && bh > 0) {
            BitBlt(screenHdc, bx, by, bw, bh, hdc, bx, by, SRCCOPY);
        }

        SelectObject(hdc, oldBmp);
        DeleteObject(hBmp);
        DeleteDC(hdc);
    }

    HWND CreateCtrl(const wchar_t* cls, const wchar_t* text, DWORD style,
                    int x, int y, int w, int h, int id = 0, DWORD exStyle = 0,
                    HFONT customFont = nullptr, int tabPage = -1, bool insideCard = false) {
        DWORD vis = (tabPage == -1 || tabPage == 0) ? WS_VISIBLE : 0;
        HWND c = CreateWindowExW(exStyle, cls, text, style | WS_CHILD | vis | WS_CLIPSIBLINGS,
                                 S(x), S(y), S(w), S(h), hwnd,
                                 reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hInst, nullptr);
        SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(customFont ? customFont : hFont), TRUE);
        if (tabPage >= 0 && tabPage < 3) {
            tabCtrls[tabPage].push_back(c);
        }
        if (insideCard) {
            cardCtrls.push_back(c);
        }
        return c;
    }

    void SwitchTab(int tabIdx) {
        if (tabIdx < 0 || tabIdx >= 3) return;
        activeTab = tabIdx;
        for (int t = 0; t < 3; ++t) {
            int cmd = (t == tabIdx) ? SW_SHOW : SW_HIDE;
            for (HWND h : tabCtrls[t]) {
                ShowWindow(h, cmd);
            }
        }
        InvalidateRect(hwnd, nullptr, TRUE);
    }

    void PopulateDevices() {
        ComPtr<IMMDeviceEnumerator> enumerator;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                    __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(enumerator.Put())))) {
            return;
        }

        std::wstring curIn  = GetComboText(IDC_CB_INPUT);
        std::wstring curOut = GetComboText(IDC_CB_OUTPUT);
        if (curIn.empty())  curIn  = cfg.inDevice;
        if (curOut.empty()) curOut = cfg.outDevice;

        HWND cbIn  = Ctrl(IDC_CB_INPUT);
        HWND cbOut = Ctrl(IDC_CB_OUTPUT);
        SendMessageW(cbIn,  CB_RESETCONTENT, 0, 0);
        SendMessageW(cbOut, CB_RESETCONTENT, 0, 0);

        auto capDevs = EnumerateDevices(enumerator.ptr, eCapture);
        int selIn = 0;
        for (size_t i = 0; i < capDevs.size(); ++i) {
            SendMessageW(cbIn, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(capDevs[i].name.c_str()));
            if (!curIn.empty() && ToLower(capDevs[i].name).find(ToLower(curIn)) != std::wstring::npos) {
                selIn = static_cast<int>(i);
            }
        }
        if (!capDevs.empty()) SendMessageW(cbIn, CB_SETCURSEL, selIn, 0);

        auto renDevs = EnumerateDevices(enumerator.ptr, eRender);
        int selOut = 0;
        for (size_t i = 0; i < renDevs.size(); ++i) {
            SendMessageW(cbOut, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(renDevs[i].name.c_str()));
            if (!curOut.empty() && ToLower(renDevs[i].name).find(ToLower(curOut)) != std::wstring::npos) {
                selOut = static_cast<int>(i);
            }
        }
        if (!renDevs.empty()) SendMessageW(cbOut, CB_SETCURSEL, selOut, 0);
    }

    std::wstring GetComboText(int id) const {
        HWND cb = Ctrl(id);
        LRESULT idx = SendMessageW(cb, CB_GETCURSEL, 0, 0);
        if (idx == CB_ERR) return L"";
        LRESULT len = SendMessageW(cb, CB_GETLBTEXTLEN, idx, 0);
        if (len <= 0) return L"";
        std::wstring s(static_cast<size_t>(len), L'\0');
        SendMessageW(cb, CB_GETLBTEXT, idx, reinterpret_cast<LPARAM>(s.data()));
        return s;
    }

    InputSource GetSelectedSource() const {
        if (IsChecked(IDC_RAD_SRC_WIFI)) return InputSource::WifiUdp;
        if (IsChecked(IDC_RAD_SRC_BT))   return InputSource::BluetoothA2dp;
        return InputSource::LineIn;
    }

    void SyncWirelessFieldsToUi(InputSource src) {
        SetWindowTextW(Ctrl(IDC_ED_UDP_PORT), std::to_wstring(cfg.udpPort).c_str());
        if (src == InputSource::BluetoothA2dp) {
            SetWindowTextW(Ctrl(IDC_ED_WIFI_BUF),  FormatDouble(cfg.btBufferMs, 1).c_str());
            SetWindowTextW(Ctrl(IDC_ED_WIFI_TRIM), FormatDouble(cfg.btTrimDb, 1).c_str());
            SetWindowTextW(Ctrl(IDC_ST_BUF_RANGE), L"(10-100 ms)");
        } else if (src == InputSource::WifiUdp) {
            SetWindowTextW(Ctrl(IDC_ED_WIFI_BUF),  FormatDouble(cfg.wifiBufferMs, 1).c_str());
            SetWindowTextW(Ctrl(IDC_ED_WIFI_TRIM), FormatDouble(cfg.wifiTrimDb, 1).c_str());
            SetWindowTextW(Ctrl(IDC_ST_BUF_RANGE), L"(15-80 ms)");
        } else {
            SetWindowTextW(Ctrl(IDC_ED_WIFI_BUF),  FormatDouble(cfg.wifiBufferMs, 1).c_str());
            SetWindowTextW(Ctrl(IDC_ED_WIFI_TRIM), FormatDouble(cfg.wifiTrimDb, 1).c_str());
            SetWindowTextW(Ctrl(IDC_ST_BUF_RANGE), L"(Line-In)");
        }
    }

    void RefreshNumericFieldsFromConfig() {
        SyncWirelessFieldsToUi(cfg.inputSource);
        SetWindowTextW(Ctrl(IDC_ED_XO_HZ),       FormatDouble(cfg.crossoverHz, 1).c_str());
        SetWindowTextW(Ctrl(IDC_ED_SUB_PREAMP),  FormatDouble(cfg.subPreampDb, 2).c_str());
        SetWindowTextW(Ctrl(IDC_ED_MASTER_TRIM), FormatDouble(cfg.masterTrimDb, 2).c_str());
        SetWindowTextW(Ctrl(IDC_ED_LR_DELAY),    FormatDouble(cfg.lrDelayMs, 2).c_str());
        SetWindowTextW(Ctrl(IDC_ED_SUB_DELAY),   FormatDouble(cfg.subDelayMs, 2).c_str());
        SetWindowTextW(Ctrl(IDC_ED_LR_HS_FREQ),  FormatDouble(cfg.lrHsFreqHz, 0).c_str());
        SetWindowTextW(Ctrl(IDC_ED_LR_HS_GAIN),  FormatDouble(cfg.lrHsGainDb, 2).c_str());
    }

    void SyncConfigToUi() {
        SetChecked(IDC_RAD_SRC_LINEIN, cfg.inputSource == InputSource::LineIn);
        SetChecked(IDC_RAD_SRC_WIFI,   cfg.inputSource == InputSource::WifiUdp);
        SetChecked(IDC_RAD_SRC_BT,     cfg.inputSource == InputSource::BluetoothA2dp);
        SetChecked(IDC_CHK_EXCL_IN,  cfg.exclusiveIn);
        SetChecked(IDC_CHK_EXCL_OUT, cfg.exclusiveOut);

        SetChecked(IDC_CHK_DSP_EN, cfg.dspEnabled);
        SetChecked(IDC_CHK_LR_HS,  cfg.lrHsEnabled);
        SetWindowTextW(Ctrl(IDC_ED_LR_EQ),  cfg.lrEqFile.c_str());
        SetWindowTextW(Ctrl(IDC_ED_SUB_EQ), cfg.subEqFile.c_str());


        RefreshNumericFieldsFromConfig();
        UpdateSourceControlStates();
        UpdateDspControlStates();
        UpdateTelemetryUi();
    }

    void SyncUiToConfig() {
        cfg.inputSource = GetSelectedSource();
        std::wstring inDev  = GetComboText(IDC_CB_INPUT);
        std::wstring outDev = GetComboText(IDC_CB_OUTPUT);
        if (!inDev.empty())  cfg.inDevice  = inDev;
        if (!outDev.empty()) cfg.outDevice = outDev;

        cfg.exclusiveIn  = IsChecked(IDC_CHK_EXCL_IN);
        cfg.exclusiveOut = IsChecked(IDC_CHK_EXCL_OUT);

        cfg.udpPort = std::clamp(static_cast<int>(std::llround(ParseDoubleSafe(GetEditText(IDC_ED_UDP_PORT), 9090.0))), 1024, 65535);
        if (cfg.inputSource == InputSource::BluetoothA2dp) {
            cfg.btBufferMs = std::clamp(ParseDoubleSafe(GetEditText(IDC_ED_WIFI_BUF), 25.0), 10.0, 100.0);
            cfg.btTrimDb   = std::clamp(ParseDoubleSafe(GetEditText(IDC_ED_WIFI_TRIM), 0.0), -60.0, 12.0);
        } else if (cfg.inputSource == InputSource::WifiUdp) {
            cfg.wifiBufferMs = std::clamp(ParseDoubleSafe(GetEditText(IDC_ED_WIFI_BUF), 30.0), 15.0, 80.0);
            cfg.wifiTrimDb   = std::clamp(ParseDoubleSafe(GetEditText(IDC_ED_WIFI_TRIM), -14.0), -60.0, 12.0);
        }

        cfg.dspEnabled   = IsChecked(IDC_CHK_DSP_EN);
        cfg.crossoverHz  = std::clamp(ParseDoubleSafe(GetEditText(IDC_ED_XO_HZ), 80.0), 20.0, 20000.0);
        cfg.subPreampDb  = std::clamp(ParseDoubleSafe(GetEditText(IDC_ED_SUB_PREAMP), 1.0), -60.0, 24.0);
        cfg.masterTrimDb = std::clamp(ParseDoubleSafe(GetEditText(IDC_ED_MASTER_TRIM), 0.0), -60.0, 24.0);
        cfg.lrDelayMs    = std::clamp(ParseDoubleSafe(GetEditText(IDC_ED_LR_DELAY), 3.75), 0.0, 200.0);
        cfg.subDelayMs   = std::clamp(ParseDoubleSafe(GetEditText(IDC_ED_SUB_DELAY), 0.0), 0.0, 200.0);
        cfg.lrHsEnabled  = IsChecked(IDC_CHK_LR_HS);
        cfg.lrHsFreqHz   = std::clamp(ParseDoubleSafe(GetEditText(IDC_ED_LR_HS_FREQ), 13000.0), 20.0, 20000.0);
        cfg.lrHsGainDb   = std::clamp(ParseDoubleSafe(GetEditText(IDC_ED_LR_HS_GAIN), -5.0), -60.0, 24.0);
        cfg.lrEqFile     = TrimW(GetEditText(IDC_ED_LR_EQ));
        cfg.subEqFile    = TrimW(GetEditText(IDC_ED_SUB_EQ));


        // Autofill clamped values back into edit boxes so UI always matches active limits
        RefreshNumericFieldsFromConfig();
    }

    void UpdateSourceControlStates() {
        bool running = engine.IsRunning();
        InputSource src = GetSelectedSource();
        bool isLineIn = (src == InputSource::LineIn);
        bool isWifi   = (src == InputSource::WifiUdp);
        bool isWireless = (isWifi || src == InputSource::BluetoothA2dp);

        EnableWindow(Ctrl(IDC_RAD_SRC_LINEIN), !running);
        EnableWindow(Ctrl(IDC_RAD_SRC_WIFI),   !running);
        EnableWindow(Ctrl(IDC_RAD_SRC_BT),     !running);
        EnableWindow(Ctrl(IDC_CB_INPUT),       !running && isLineIn);
        EnableWindow(Ctrl(IDC_CHK_EXCL_IN),    !running && isLineIn);
        EnableWindow(Ctrl(IDC_CB_OUTPUT),      !running);
        EnableWindow(Ctrl(IDC_BTN_REFRESH),    !running);
        EnableWindow(Ctrl(IDC_CHK_EXCL_OUT),   !running);

        EnableWindow(Ctrl(IDC_ED_UDP_PORT),    !running && isWifi);
        EnableWindow(Ctrl(IDC_ED_WIFI_BUF),    isWireless);
        EnableWindow(Ctrl(IDC_ED_WIFI_TRIM),   isWireless);
        EnableWindow(Ctrl(IDC_BTN_APPLY_WIFI), running && isWireless);

        bool btRunning = running && (src == InputSource::BluetoothA2dp);
        EnableWindow(Ctrl(IDC_BTN_BT_CONNECT),   btRunning);
        EnableWindow(Ctrl(IDC_BTN_BT_PREV),      btRunning);
        EnableWindow(Ctrl(IDC_BTN_BT_PLAYPAUSE), btRunning);
        EnableWindow(Ctrl(IDC_BTN_BT_NEXT),      btRunning);
    }

    void UpdateDspControlStates() {
        BOOL en = IsChecked(IDC_CHK_DSP_EN) ? TRUE : FALSE;
        BOOL hsEn = (en && IsChecked(IDC_CHK_LR_HS)) ? TRUE : FALSE;
        int ids[] = {
            IDC_ED_XO_HZ, IDC_ED_SUB_PREAMP, IDC_ED_MASTER_TRIM,
            IDC_ED_LR_DELAY, IDC_ED_SUB_DELAY, IDC_CHK_LR_HS,
            IDC_ED_LR_EQ, IDC_BTN_BROWSE_LR, IDC_BTN_CLEAR_LR,
            IDC_ED_SUB_EQ, IDC_BTN_BROWSE_SUB, IDC_BTN_CLEAR_SUB
        };
        for (int id : ids) EnableWindow(Ctrl(id), en);
        EnableWindow(Ctrl(IDC_ED_LR_HS_FREQ), hsEn);
        EnableWindow(Ctrl(IDC_ED_LR_HS_GAIN), hsEn);
    }

    void UpdateRunStateUi(bool running) {
        if (!running) btPlayingUi = false;
        InvalidateRect(Ctrl(IDC_BTN_START_STOP), nullptr, FALSE);
        EnableWindow(Ctrl(IDC_BTN_RELOAD_DSP), running);
        RECT hdrRc{ 0, 0, S(560), S(76) };
        InvalidateRect(hwnd, &hdrRc, FALSE);

        UpdateSourceControlStates();
        UpdateTelemetryUi();
        InvalidateRect(hwnd, nullptr, FALSE);

        if (trayAdded) {
            nid.uFlags = NIF_ICON | NIF_TIP;
            nid.hIcon  = running ? hIconRunSm : hIconStopSm;
            wcscpy_s(nid.szTip, running ? L"Cutlat Audio Bridge (Running)" : L"Cutlat Audio Bridge (Stopped)");
            Shell_NotifyIconW(NIM_MODIFY, &nid);
        }
    }

    int MeasureNowPlayingOverflowPx() const {
        if (!hwnd) return 0;
        HDC hdc = GetDC(hwnd);
        HGDIOBJ oldF = SelectObject(hdc, hFont);
        SIZE sz{};
        GetTextExtentPoint32W(hdc, nowPlayingText.c_str(), static_cast<int>(nowPlayingText.size()), &sz);
        SelectObject(hdc, oldF);
        ReleaseDC(hwnd, hdc);
        int viewW = S(322);
        return (sz.cx > viewW) ? (sz.cx - viewW + S(8)) : 0;
    }

    void SetNowPlayingText(const std::wstring& txt) {
        if (txt == nowPlayingText) return;
        nowPlayingText = txt;
        marqueeOffsetPx = 0;
        marqueeDir = 1;
        marqueePauseTicks = 35;

        int overflow = MeasureNowPlayingOverflowPx();
        if (overflow > 0 && !marqueeActive) {
            marqueeActive = true;
            SetTimer(hwnd, IDT_MARQUEE, 40, nullptr);
        } else if (overflow <= 0 && marqueeActive) {
            marqueeActive = false;
            KillTimer(hwnd, IDT_MARQUEE);
        }

        if (activeTab == 0) {
            RECT rc{ S(196), S(303), S(532), S(327) };
            InvalidateRect(hwnd, &rc, FALSE);
        }
    }

    void TickNowPlayingMarquee() {
        if (activeTab != 0 || !IsWindowVisible(hwnd)) return;
        int overflow = MeasureNowPlayingOverflowPx();
        if (overflow <= 0) {
            marqueeOffsetPx = 0;
            if (marqueeActive) {
                marqueeActive = false;
                KillTimer(hwnd, IDT_MARQUEE);
            }
            return;
        }

        if (marqueePauseTicks > 0) {
            --marqueePauseTicks;
            return;
        }

        marqueeOffsetPx += marqueeDir * std::max(1, S(1));
        if (marqueeOffsetPx >= overflow) {
            marqueeOffsetPx = overflow;
            marqueeDir = -1;
            marqueePauseTicks = 35;
        } else if (marqueeOffsetPx <= 0) {
            marqueeOffsetPx = 0;
            marqueeDir = 1;
            marqueePauseTicks = 35;
        }

        RECT rc{ S(196), S(303), S(532), S(327) };
        InvalidateRect(hwnd, &rc, FALSE);
    }

    static std::wstring FormatCompactCodec(const std::wstring& raw) {
        if (raw.empty()) return L"Idle";
        // Strip redundant "| 48000 Hz" / "| 44100 Hz" since Source Rate has its own pill
        std::wstring out = raw;
        const wchar_t* patterns[] = { L" | 48000 Hz", L" | 44100 Hz", L" | 96000 Hz", L" | 88200 Hz" };
        for (const wchar_t* pat : patterns) {
            size_t p = out.find(pat);
            if (p != std::wstring::npos) {
                out.erase(p, wcslen(pat));
            }
        }
        // Drop redundant channel-layout wording ("Stereo")
        for (;;) {
            std::wstring low = out;
            for (auto& ch : low) ch = static_cast<wchar_t>(std::towlower(ch));
            size_t p = low.find(L"stereo");
            if (p == std::wstring::npos) break;
            size_t b = p, e = p + 6;
            if (b >= 1 && e < out.size() && out[b - 1] == L'(' && out[e] == L')') { --b; ++e; }
            if (b >= 3 && out.compare(b - 3, 3, L" | ") == 0) b -= 3;
            else if (out.compare(e, 3, L" | ") == 0) e += 3;
            else if (b >= 1 && (out[b - 1] == L' ' || out[b - 1] == L',')) --b;
            out.erase(b, e - b);
        }
        while (!out.empty() && (out.back() == L' ' || out.back() == L'|' || out.back() == L',')) out.pop_back();
        return out.empty() ? std::wstring(L"Idle") : out;
    }

    HWND CreateRoundedEdit(const wchar_t* text, DWORD style, int x, int y, int w, int h,
                           int id, HFONT customFont, int tabPage) {
        // Inset borderless EDIT inside a GDI+ rounded frame (no 3D sunken bevel!)
        // Single-line EDITs top-align text, so offset y by +5 px for optical vertical centering in 24 px boxes
        bool multi = (style & ES_MULTILINE) != 0;
        int iy = y + 5;
        int ih = multi ? (h - 10) : (h - 8);
        HWND e = CreateCtrl(L"EDIT", text, style, x + 6, iy, w - 12, ih, id, 0, customFont, tabPage, true);
        editFrames.push_back({ e, tabPage, x, y, w, h });
        return e;
    }

    void ApplyTelemetry(const TelemetryPillData& next) {
        if (next != telem) {
            telem = next;
            if (activeTab == 0) {
                RECT rc{ S(14), S(349), S(546), S(538) };
                InvalidateRect(hwnd, &rc, FALSE);
            }
        }
    }

    void UpdateTelemetryUi() {
        InputSource uiSrc = GetSelectedSource();
        TelemetryPillData next;

        if (!engine.IsRunning()) {
            SetNowPlayingText(uiSrc == InputSource::BluetoothA2dp ? L"(Not connected)" : L"(Bluetooth A2DP inactive)");
            next.state = L"Stopped";
            next.codec = uiSrc == InputSource::WifiUdp ? L"PCM 16-bit (UDP)" : (uiSrc == InputSource::BluetoothA2dp ? L"LDAC / aptX HD" : L"WASAPI Line-In");
            ApplyTelemetry(next);
            return;
        }

        if (engine.IsBtSession()) {
            BtTelemetry t = engine.GetBtTelemetry();
            const wchar_t* stateStr = L"Stopped";
            switch (t.state) {
                case BtTelemetry::State::Starting:  stateStr = L"Starting";  break;
                case BtTelemetry::State::Ready:     stateStr = L"Ready";     break;
                case BtTelemetry::State::Connected: stateStr = L"Connected"; break;
                case BtTelemetry::State::Buffering: stateStr = L"Buffering"; break;
                case BtTelemetry::State::Streaming: stateStr = L"Streaming"; break;
                case BtTelemetry::State::Paused:    stateStr = L"Paused";    break;
                default:                            stateStr = L"Stopped";   break;
            }
            if (btPlayingUi != t.isPlaying) {
                btPlayingUi = t.isPlaying;
                InvalidateRect(Ctrl(IDC_BTN_BT_PLAYPAUSE), nullptr, FALSE);
            }
            std::wstring trackText = t.nowPlaying.empty()
                ? (t.peerAddr.empty() ? L"Waiting for phone..." : L"Connected (" + t.peerAddr + L")")
                : t.nowPlaying;
            SetNowPlayingText(trackText);

            if (trayAdded && !t.nowPlaying.empty()) {
                nid.uFlags = NIF_TIP;
                std::wstring tip = L"Cutlat BT: " + t.nowPlaying;
                if (tip.size() >= 127) tip.resize(126);
                wcscpy_s(nid.szTip, tip.c_str());
                Shell_NotifyIconW(NIM_MODIFY, &nid);
            }

            std::wostringstream bufOss, driftOss;
            bufOss << std::fixed << std::setprecision(1) << t.bufferCurMs << L" / " << t.bufferTargetMs << L" ms";
            driftOss << std::showpos << std::fixed << std::setprecision(0) << t.driftPpm << std::noshowpos << L" ppm";

            next.state         = stateStr;
            next.stateActive   = (t.state == BtTelemetry::State::Streaming || t.state == BtTelemetry::State::Connected);
            next.codec         = FormatCompactCodec(t.codecInfo);
            next.codecActive   = !t.codecInfo.empty();
            next.bufFill       = bufOss.str();
            next.drift         = driftOss.str();
            next.btVol         = std::to_wstring(t.avrcpVolumePct) + L"%";
            next.gap           = L"N/A (USB)";
            next.lostLate      = L"N/A";
            next.underruns     = std::to_wstring(t.underruns);
            next.overruns      = std::to_wstring(t.overruns);
            next.rate          = std::to_wstring(t.inSampleRate) + L" Hz";
            next.underrunAlert = (t.underruns > 0);
            next.overrunAlert  = (t.overruns > 0);
            next.lostAlert     = false;
            ApplyTelemetry(next);
            return;
        }

        SetNowPlayingText(L"(Available in Bluetooth A2DP mode)");

        if (!engine.IsWifiSession()) {
            next.state         = L"Streaming";
            next.stateActive   = true;
            next.codec         = L"WASAPI Line-In";
            next.codecActive   = true;
            next.bufFill       = L"Hardware";
            next.drift         = L"0 ppm";
            next.btVol         = L"N/A";
            next.gap           = L"N/A";
            next.lostLate      = L"N/A";
            next.underruns     = L"0";
            next.overruns      = L"0";
            next.rate          = L"48000 Hz";
            ApplyTelemetry(next);
            return;
        }

        UdpTelemetry t = engine.GetUdpTelemetry();
        const wchar_t* stateStr = L"Stopped";
        switch (t.state) {
            case UdpTelemetry::State::Listening: stateStr = L"Listening";    break;
            case UdpTelemetry::State::Buffering: stateStr = L"Buffering";    break;
            case UdpTelemetry::State::Streaming: stateStr = L"Streaming";    break;
            case UdpTelemetry::State::Silent:    stateStr = L"Silent (DTX)"; break;
            default:                             stateStr = L"Stopped";      break;
        }

        std::wostringstream bufOss, driftOss, gapOss;
        bufOss   << std::fixed << std::setprecision(1) << t.bufferCurMs << L" / " << t.bufferTargetMs << L" ms";
        driftOss << std::showpos << std::fixed << std::setprecision(0) << t.driftPpm << std::noshowpos << L" ppm";
        gapOss   << std::fixed << std::setprecision(1) << t.arrivalAvgMs << L" / " << t.arrivalP99Ms << L" / " << t.arrivalMaxMs << L" ms";

        next.state         = stateStr;
        next.stateActive   = (t.state == UdpTelemetry::State::Streaming || t.state == UdpTelemetry::State::Silent);
        next.codec         = L"PCM 16-bit (UDP)";
        next.codecActive   = !t.senderIp.empty();
        next.bufFill       = bufOss.str();
        next.drift         = driftOss.str();
        next.btVol         = L"App";
        next.gap           = gapOss.str();
        next.lostLate      = std::to_wstring(t.lostPackets) + L" / " + std::to_wstring(t.latePackets);
        next.underruns     = std::to_wstring(t.underruns);
        next.overruns      = std::to_wstring(t.overruns);
        next.rate          = L"48000 Hz";
        next.underrunAlert = (t.underruns > 0);
        next.overrunAlert  = (t.overruns > 0);
        next.lostAlert     = (t.lostPackets > 0);
        ApplyTelemetry(next);
    }

    void RefreshTaskStatus() {
        taskInstalled = IsStartupTaskInstalled();
        InvalidateRect(Ctrl(IDC_BTN_TASK), nullptr, FALSE);
        SetWindowTextW(Ctrl(IDC_ST_TASK_STATUS),
                       taskInstalled ? L"Task Scheduler: Installed (auto-starts in tray at logon)"
                                     : L"Task Scheduler: Not installed");
    }

    void AppendLog(const std::wstring& line) {
        HWND ed = Ctrl(IDC_ED_LOG);
        int len = GetWindowTextLengthW(ed);
        if (len > 30000) {
            SetWindowTextW(ed, L"");
            len = 0;
        }
        std::wstring text = (len > 0 ? L"\r\n" : L"") + line;
        SendMessageW(ed, EM_SETSEL, len, len);
        SendMessageW(ed, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(text.c_str()));
        SendMessageW(ed, EM_SCROLLCARET, 0, 0);
    }

    void BrowseEqFile(int targetEditId) {
        wchar_t fileBuf[MAX_PATH] = {};
        std::wstring cur = GetEditText(targetEditId);
        if (!cur.empty() && cur.size() < MAX_PATH) {
            wcscpy_s(fileBuf, cur.c_str());
        }
        OPENFILENAMEW ofn{};
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = hwnd;
        ofn.lpstrFilter = L"EAPO / REW Calibration Files (*.txt)\0*.txt\0All Files (*.*)\0*.*\0";
        ofn.lpstrFile = fileBuf;
        ofn.nMaxFile = MAX_PATH;
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;
        if (GetOpenFileNameW(&ofn)) {
            SetWindowTextW(Ctrl(targetEditId), fileBuf);
        }
    }

    HICON LoadAppIcon(UINT resId, bool smallIcon) const {
        int cx = GetSystemMetrics(smallIcon ? SM_CXSMICON : SM_CXICON);
        int cy = GetSystemMetrics(smallIcon ? SM_CYSMICON : SM_CYICON);
        HICON h = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(resId), IMAGE_ICON, cx, cy, LR_DEFAULTCOLOR));
        return h ? h : LoadIconW(nullptr, IDI_APPLICATION);
    }

    void InitTrayIcon() {
        hIconRunLg  = LoadAppIcon(IDI_APP_RUNNING, false);
        hIconStopLg = LoadAppIcon(IDI_APP_STOPPED, false);
        hIconRunSm  = LoadAppIcon(IDI_APP_RUNNING, true);
        hIconStopSm = LoadAppIcon(IDI_APP_STOPPED, true);

        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd;
        nid.uID = 1;
        nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        nid.uCallbackMessage = WM_APP_TRAY;
        nid.hIcon = hIconStopSm;
        wcscpy_s(nid.szTip, L"Cutlat Audio Bridge (Stopped)");
        trayAdded = (Shell_NotifyIconW(NIM_ADD, &nid) != FALSE);
    }

    void RemoveTrayIcon() {
        if (trayAdded) {
            Shell_NotifyIconW(NIM_DELETE, &nid);
            trayAdded = false;
        }
    }

    void ShowTrayMenu() {
        HMENU menu = CreatePopupMenu();
        AppendMenuW(menu, MF_STRING, IDM_TRAY_SHOW, L"Show Window");
        AppendMenuW(menu, MF_STRING, IDM_TRAY_TOGGLE, engine.IsRunning() ? L"Stop Bridge" : L"Start Bridge");
        if (engine.IsRunning()) {
            AppendMenuW(menu, MF_STRING, IDM_TRAY_RELOAD, L"Reload DSP");
            if (engine.IsBtSession()) {
                AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                AppendMenuW(menu, MF_STRING, IDM_TRAY_BT_TOGGLE, L"BT: Play / Pause");
                AppendMenuW(menu, MF_STRING, IDM_TRAY_BT_NEXT,   L"BT: Next Track");
                AppendMenuW(menu, MF_STRING, IDM_TRAY_BT_PREV,   L"BT: Previous Track");
            }
        }
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, IDM_TRAY_EXIT, L"Exit");

        POINT pt;
        GetCursorPos(&pt);
        SetForegroundWindow(hwnd);
        TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
        DestroyMenu(menu);
    }

    void PaintCombo(HWND h, HDC hdc) const {
        RECT rc{};
        GetClientRect(h, &rc);
        int w = rc.right, hh = rc.bottom;
        if (w <= 0 || hh <= 0) return;
        Gdiplus::Graphics g(hdc);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        Gdiplus::SolidBrush bgBr(TC(255, 255, 255));
        g.FillRectangle(&bgBr, 0, 0, w, hh);

        bool en = IsWindowEnabled(h) != FALSE;
        bool dropped = SendMessageW(h, CB_GETDROPPEDSTATE, 0, 0) != 0;
        bool foc = (GetFocus() == h);
        bool active = en && (foc || dropped);
        FillAndStrokeRoundRect(g, 0.5f, 0.5f, static_cast<Gdiplus::REAL>(w) - 1.0f, static_cast<Gdiplus::REAL>(hh) - 1.0f,
                               static_cast<Gdiplus::REAL>(S(5)),
                               en ? TC(255, 255, 255) : TC(242, 245, 248),
                               active ? TC(118, 185, 0) : TC(198, 206, 214), active ? 1.4f : 1.0f);

        wchar_t buf[256] = {};
        int sel = static_cast<int>(SendMessageW(h, CB_GETCURSEL, 0, 0));
        if (sel >= 0 && SendMessageW(h, CB_GETLBTEXTLEN, sel, 0) < 255) {
            SendMessageW(h, CB_GETLBTEXT, sel, reinterpret_cast<LPARAM>(buf));
        }
        HGDIOBJ oldF = SelectObject(hdc, hFont);
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, en ? TR(30, 38, 46) : TR(140, 148, 156));
        RECT tr{ S(10), 0, w - S(28), hh };
        DrawTextW(hdc, buf, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
        SelectObject(hdc, oldF);

        Gdiplus::Pen chev(en ? TC(78, 130, 0) : TC(166, 174, 182), 1.6f);
        chev.SetStartCap(Gdiplus::LineCapRound);
        chev.SetEndCap(Gdiplus::LineCapRound);
        chev.SetLineJoin(Gdiplus::LineJoinRound);
        float cx = static_cast<float>(w - S(14)), cy = static_cast<float>(hh) * 0.5f;
        Gdiplus::PointF pts[3] = { { cx - 4.0f, cy - 2.0f }, { cx, cy + 2.2f }, { cx + 4.0f, cy - 2.0f } };
        g.DrawLines(&chev, pts, 3);
    }

    void DrawComboItem(const DRAWITEMSTRUCT* dis) const {
        if (static_cast<int>(dis->itemID) < 0) return;
        if (dis->itemState & ODS_COMBOBOXEDIT) return;
        HDC hdc = dis->hDC;
        bool sel = (dis->itemState & ODS_SELECTED) != 0;
        HBRUSH br = CreateSolidBrush(sel ? TR(226, 240, 206) : TR(255, 255, 255));
        FillRect(hdc, &dis->rcItem, br);
        DeleteObject(br);
        wchar_t buf[256] = {};
        if (SendMessageW(dis->hwndItem, CB_GETLBTEXTLEN, dis->itemID, 0) < 255) {
            SendMessageW(dis->hwndItem, CB_GETLBTEXT, dis->itemID, reinterpret_cast<LPARAM>(buf));
        }
        HGDIOBJ oldF = SelectObject(hdc, hFont);
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, TR(30, 38, 46));
        RECT tr = dis->rcItem;
        tr.left += S(8);
        DrawTextW(hdc, buf, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
        SelectObject(hdc, oldF);
    }
    void RebuildBrushes() {
        if (hBrushBg)           DeleteObject(hBrushBg);
        if (hBrushCard)         DeleteObject(hBrushCard);
        if (hBrushStatusBar)    DeleteObject(hBrushStatusBar);
        if (hBrushDisabledEdit) DeleteObject(hBrushDisabledEdit);
        hBrushBg           = CreateSolidBrush(TR(244, 246, 248));
        hBrushCard         = CreateSolidBrush(TR(255, 255, 255));
        hBrushStatusBar    = CreateSolidBrush(TR(232, 237, 241));
        hBrushDisabledEdit = CreateSolidBrush(TR(242, 245, 248));
    }

    static BOOL CALLBACK ThemeChildProc(HWND h, LPARAM) {
        wchar_t cls[32] = {};
        GetClassNameW(h, cls, 32);
        if (_wcsicmp(cls, L"ComboBox") == 0) {
            COMBOBOXINFO cbi{};
            cbi.cbSize = sizeof(cbi);
            if (GetComboBoxInfo(h, &cbi) && cbi.hwndList) {
                SetWindowTheme(cbi.hwndList, g_dark ? L"DarkMode_Explorer" : nullptr, nullptr);
            }
            InvalidateRect(h, nullptr, TRUE);
        } else if (_wcsicmp(cls, L"Edit") == 0) {
            SetWindowTheme(h, g_dark ? L"DarkMode_Explorer" : nullptr, nullptr);
        }
        return TRUE;
    }

    void ApplyChromeTheme() {
        BOOL useDark = g_dark ? TRUE : FALSE;
        DwmSetWindowAttribute(hwnd, 19, &useDark, sizeof(useDark));
        DwmSetWindowAttribute(hwnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &useDark, sizeof(useDark));
        SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        {
            bool active = (GetForegroundWindow() == hwnd);
            SendMessageW(hwnd, WM_NCACTIVATE, active ? FALSE : TRUE, 0);
            SendMessageW(hwnd, WM_NCACTIVATE, active ? TRUE : FALSE, 0);
        }
        RedrawWindow(hwnd, nullptr, nullptr, RDW_FRAME | RDW_INVALIDATE);
        EnumChildWindows(hwnd, ThemeChildProc, 0);
    }

    void ToggleTheme() {
        g_dark = !g_dark;
        cfg.darkMode = g_dark;
        RebuildBrushes();
        ApplyChromeTheme();
        SaveConfigIni(cfg);
        RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
    }

    void BuildControls() {
        HDC hdc = GetDC(hwnd);
        dpi = GetDeviceCaps(hdc, LOGPIXELSX);
        ReleaseDC(hwnd, hdc);

        hFont = CreateFontW(-MulDiv(9, dpi, 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        hBoldFont = CreateFontW(-MulDiv(9, dpi, 72), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        hTitleFont = CreateFontW(-MulDiv(12, dpi, 72), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                                 DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                 CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        hSubFont = CreateFontW(-MulDiv(8, dpi, 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        hMonoFont = CreateFontW(-MulDiv(8, dpi, 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas");
        hIconFont = CreateFontW(-MulDiv(10, dpi, 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe MDL2 Assets");
        hIconFontLg = CreateFontW(-MulDiv(12, dpi, 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                  DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                  CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe MDL2 Assets");

        g_dark = cfg.darkMode;
        RebuildBrushes();
        ApplyChromeTheme();

        // ====================================================================
        // Uniform section rhythm (all tabs):
        //   card top + 8..26  : section title
        //   card top + 36     : first 24 px control row (center = card top + 48)
        //   row pitch         : 34 px (38 px in the 2-row DSP cards)
        //   card bottom pad   : 14 px
        // ====================================================================

        // TAB 0: Audio & Bridge
        CreateCtrl(L"BUTTON", L"WASAPI Line-In", BS_OWNERDRAW | WS_TABSTOP, 28, 162, 124, 20, IDC_RAD_SRC_LINEIN, 0, nullptr, 0, true);
        CreateCtrl(L"BUTTON", L"Wi-Fi (UDP)", BS_OWNERDRAW | WS_TABSTOP, 166, 162, 102, 20, IDC_RAD_SRC_WIFI, 0, nullptr, 0, true);
        CreateCtrl(L"BUTTON", L"Bluetooth (LDAC / aptX)", BS_OWNERDRAW | WS_TABSTOP, 282, 162, 188, 20, IDC_RAD_SRC_BT, 0, nullptr, 0, true);

        CreateCtrl(L"STATIC", L"Capture Device", 0, 28, 192, 94, 18, 0, 0, nullptr, 0, true);
        CreateCtrl(L"COMBOBOX", L"", CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS | WS_VSCROLL | WS_TABSTOP, 128, 188, 368, 220, IDC_CB_INPUT, 0, nullptr, 0, true);
        CreateCtrl(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 500, 188, 32, 24, IDC_BTN_REFRESH, 0, nullptr, 0, true);

        CreateCtrl(L"STATIC", L"Output Device", 0, 28, 220, 94, 18, 0, 0, nullptr, 0, true);
        CreateCtrl(L"COMBOBOX", L"", CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS | WS_VSCROLL | WS_TABSTOP, 128, 216, 404, 220, IDC_CB_OUTPUT, 0, nullptr, 0, true);

        for (int cbId : { static_cast<int>(IDC_CB_INPUT), static_cast<int>(IDC_CB_OUTPUT) }) {
            HWND cb = Ctrl(cbId);
            SendMessageW(cb, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), S(16));
            SetWindowSubclass(cb, ComboSubclassProc, 1, 0);
        }

        CreateCtrl(L"BUTTON", L"Exclusive Capture (~3 ms)", BS_OWNERDRAW | WS_TABSTOP, 28, 246, 186, 20, IDC_CHK_EXCL_IN, 0, nullptr, 0, true);
        CreateCtrl(L"BUTTON", L"Exclusive Output (24-bit, bypasses EAPO)", BS_OWNERDRAW | WS_TABSTOP, 226, 246, 270, 20, IDC_CHK_EXCL_OUT, 0, nullptr, 0, true);

        CreateCtrl(L"STATIC", L"UDP Port", SS_CENTERIMAGE, 28, 272, 54, 24, 0, 0, nullptr, 0, true);
        CreateRoundedEdit(L"9090", ES_AUTOHSCROLL | WS_TABSTOP, 84, 272, 54, 24, IDC_ED_UDP_PORT, nullptr, 0);

        CreateCtrl(L"STATIC", L"Buffer (ms)", SS_CENTERIMAGE, 146, 272, 64, 24, 0, 0, nullptr, 0, true);
        CreateRoundedEdit(L"30.0", ES_AUTOHSCROLL | WS_TABSTOP, 212, 272, 48, 24, IDC_ED_WIFI_BUF, nullptr, 0);
        CreateCtrl(L"STATIC", L"(15-80 ms)", SS_CENTERIMAGE, 264, 272, 68, 24, IDC_ST_BUF_RANGE, 0, nullptr, 0, true);

        CreateCtrl(L"STATIC", L"Trim (dB)", SS_CENTERIMAGE, 338, 272, 54, 24, 0, 0, nullptr, 0, true);
        CreateRoundedEdit(L"-14.0", ES_AUTOHSCROLL | WS_TABSTOP, 394, 272, 52, 24, IDC_ED_WIFI_TRIM, nullptr, 0);

        CreateCtrl(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 500, 272, 32, 24, IDC_BTN_APPLY_WIFI, 0, nullptr, 0, true);

        // Bluetooth AVRCP row (Now Playing marquee pill is custom-painted at x=196..532, y=303..327)
        CreateCtrl(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 28, 303, 50, 24, IDC_BTN_BT_CONNECT, 0, nullptr, 0, true);
        CreateCtrl(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 84, 303, 32, 24, IDC_BTN_BT_PREV, 0, nullptr, 0, true);
        CreateCtrl(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 120, 303, 32, 24, IDC_BTN_BT_PLAYPAUSE, 0, nullptr, 0, true);
        CreateCtrl(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 156, 303, 32, 24, IDC_BTN_BT_NEXT, 0, nullptr, 0, true);

        // TAB 1: 2.1 DSP & EQ
        // Card A (y 124): title, enable checkbox, helper text
        CreateCtrl(L"BUTTON", L"Enable Built-in 2.1 DSP", BS_OWNERDRAW | WS_TABSTOP, 28, 162, 220, 20, IDC_CHK_DSP_EN, 0, nullptr, 1, true);
        CreateCtrl(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 500, 160, 32, 24, IDC_BTN_RELOAD_DSP, 0, nullptr, 1, true);
        CreateCtrl(L"STATIC", L"Map stereo -> FL/FR High-Pass + Mono LFE Low-Pass on 5.1 output", 0, 28, 188, 490, 16, 0, 0, hSubFont, 1, true);

        // Card B (y 224)
        CreateCtrl(L"STATIC", L"Crossover (Hz)", SS_CENTERIMAGE, 28, 260, 86, 24, 0, 0, nullptr, 1, true);
        CreateRoundedEdit(L"80.0", ES_AUTOHSCROLL | WS_TABSTOP, 118, 260, 62, 24, IDC_ED_XO_HZ, nullptr, 1);
        CreateCtrl(L"STATIC", L"Sub Preamp (dB)", SS_CENTERIMAGE, 194, 260, 94, 24, 0, 0, nullptr, 1, true);
        CreateRoundedEdit(L"1.00", ES_AUTOHSCROLL | WS_TABSTOP, 292, 260, 60, 24, IDC_ED_SUB_PREAMP, nullptr, 1);
        CreateCtrl(L"STATIC", L"Master Trim (dB)", SS_CENTERIMAGE, 366, 260, 94, 24, 0, 0, nullptr, 1, true);
        CreateRoundedEdit(L"0.00", ES_AUTOHSCROLL | WS_TABSTOP, 464, 260, 68, 24, IDC_ED_MASTER_TRIM, nullptr, 1);

        CreateCtrl(L"STATIC", L"LR Delay (ms)", SS_CENTERIMAGE, 28, 298, 86, 24, 0, 0, nullptr, 1, true);
        CreateRoundedEdit(L"3.75", ES_AUTOHSCROLL | WS_TABSTOP, 118, 298, 62, 24, IDC_ED_LR_DELAY, nullptr, 1);
        CreateCtrl(L"STATIC", L"Sub Delay (ms)", SS_CENTERIMAGE, 194, 298, 94, 24, 0, 0, nullptr, 1, true);
        CreateRoundedEdit(L"0.00", ES_AUTOHSCROLL | WS_TABSTOP, 292, 298, 60, 24, IDC_ED_SUB_DELAY, nullptr, 1);

        // Card C (y 344)
        CreateCtrl(L"BUTTON", L"LR High-Shelf", BS_OWNERDRAW | WS_TABSTOP, 28, 382, 108, 20, IDC_CHK_LR_HS, 0, nullptr, 1, true);
        CreateCtrl(L"STATIC", L"Freq (Hz)", SS_CENTERIMAGE, 146, 380, 54, 24, 0, 0, nullptr, 1, true);
        CreateRoundedEdit(L"13000", ES_AUTOHSCROLL | WS_TABSTOP, 204, 380, 66, 24, IDC_ED_LR_HS_FREQ, nullptr, 1);
        CreateCtrl(L"STATIC", L"Gain (dB)", SS_CENTERIMAGE, 286, 380, 56, 24, 0, 0, nullptr, 1, true);
        CreateRoundedEdit(L"-5.00", ES_AUTOHSCROLL | WS_TABSTOP, 346, 380, 62, 24, IDC_ED_LR_HS_GAIN, nullptr, 1);

        // Card D (y 426)
        CreateCtrl(L"STATIC", L"LR EQ (.txt)", SS_CENTERIMAGE, 28, 462, 76, 24, 0, 0, nullptr, 1, true);
        CreateRoundedEdit(L"", ES_AUTOHSCROLL | WS_TABSTOP, 108, 462, 350, 24, IDC_ED_LR_EQ, nullptr, 1);
        CreateCtrl(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 464, 462, 32, 24, IDC_BTN_BROWSE_LR, 0, nullptr, 1, true);
        CreateCtrl(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 500, 462, 32, 24, IDC_BTN_CLEAR_LR, 0, nullptr, 1, true);

        CreateCtrl(L"STATIC", L"Sub EQ (.txt)", SS_CENTERIMAGE, 28, 500, 76, 24, 0, 0, nullptr, 1, true);
        CreateRoundedEdit(L"", ES_AUTOHSCROLL | WS_TABSTOP, 108, 500, 350, 24, IDC_ED_SUB_EQ, nullptr, 1);
        CreateCtrl(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 464, 500, 32, 24, IDC_BTN_BROWSE_SUB, 0, nullptr, 1, true);
        CreateCtrl(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 500, 500, 32, 24, IDC_BTN_CLEAR_SUB, 0, nullptr, 1, true);

        // TAB 2: Log & Startup (card y 124..538)
        CreateCtrl(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 28, 160, 38, 26, IDC_BTN_TASK, 0, nullptr, 2, true);
        CreateCtrl(L"STATIC", L"Task Scheduler: Checking...", 0, 74, 165, 456, 18, IDC_ST_TASK_STATUS, 0, nullptr, 2, true);
        CreateRoundedEdit(L"", ES_MULTILINE | ES_AUTOVSCROLL | ES_READONLY | WS_VSCROLL,
                          28, 196, 504, 328, IDC_ED_LOG, hMonoFont, 2);

        // --- Persistent bottom action bar (y 548..578), right-aligned: Start/Stop, Save, Theme, Tray ---
        CreateCtrl(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 360, 548, 42, 30, IDC_BTN_START_STOP);
        CreateCtrl(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 408, 548, 42, 30, IDC_BTN_SAVE);
        CreateCtrl(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 456, 548, 42, 30, IDC_BTN_THEME);
        CreateCtrl(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 504, 548, 42, 30, IDC_BTN_TRAY);        ApplyChromeTheme();
    }
};

static GuiApp* g_app = nullptr;

static LRESULT CALLBACK ComboSubclassProc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR) {
    switch (m) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(h, &ps);
            if (g_app) g_app->PaintCombo(h, hdc);
            EndPaint(h, &ps);
            return 0;
        }
        case WM_SETFOCUS:
        case WM_KILLFOCUS:
        case WM_ENABLE:
            InvalidateRect(h, nullptr, FALSE);
            break;
        case WM_NCDESTROY:
            RemoveWindowSubclass(h, ComboSubclassProc, 1);
            break;
        default:
            break;
    }
    return DefSubclassProc(h, m, w, l);
}

LRESULT CALLBACK MainWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE:
            g_app->hwnd = hwnd;
            g_hwndMain  = hwnd;
            g_app->BuildControls();
            g_app->InitTrayIcon();
            g_app->PopulateDevices();
            g_app->SyncConfigToUi();
            g_app->UpdateRunStateUi(false);
            g_app->RefreshTaskStatus();
            SetTimer(hwnd, IDT_TELEMETRY, 1000, nullptr);
            SetTimer(hwnd, IDT_HOVER, 80, nullptr);
            return 0;

        case WM_ERASEBKGND:
            return 1;

        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            if (g_app) {
                g_app->PaintWindow(hdc, ps.rcPaint);
            }
            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_LBUTTONDOWN: {
            if (g_app) {
                int mx = static_cast<int>(static_cast<short>(LOWORD(lParam)));
                int my = static_cast<int>(static_cast<short>(HIWORD(lParam)));
                int hit = g_app->HitTestTab(mx, my);
                if (hit >= 0 && hit != g_app->activeTab) {
                    g_app->SwitchTab(hit);
                    return 0;
                }
            }
            break;
        }

        case WM_MOUSEMOVE: {
            if (g_app) {
                int mx = static_cast<int>(static_cast<short>(LOWORD(lParam)));
                int my = static_cast<int>(static_cast<short>(HIWORD(lParam)));
                int hit = g_app->HitTestTab(mx, my);
                if (hit != g_app->hoverTab) {
                    g_app->hoverTab = hit;
                    RECT strip{ 0, g_app->S(76), g_app->S(560), g_app->S(116) };
                    InvalidateRect(hwnd, &strip, FALSE);
                }
                g_app->UpdateHoverFromCursor();
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
                TrackMouseEvent(&tme);
            }
            break;
        }

        case WM_MEASUREITEM: {
            auto* mis = reinterpret_cast<MEASUREITEMSTRUCT*>(lParam);
            if (g_app && mis && mis->CtlType == ODT_COMBOBOX) {
                mis->itemHeight = static_cast<UINT>(g_app->S(20));
                return TRUE;
            }
            break;
        }

        case WM_DRAWITEM: {
            auto* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
            if (g_app && dis && dis->CtlType == ODT_COMBOBOX) {
                g_app->DrawComboItem(dis);
                return TRUE;
            }
            if (g_app && dis && dis->CtlType == ODT_BUTTON && g_app->IsOwnerDrawButtonId(static_cast<int>(dis->CtlID))) {
                g_app->DrawStyledButton(dis);
                return TRUE;
            }
            break;
        }

        case WM_SETCURSOR: {
            if (g_app && LOWORD(lParam) == HTCLIENT) {
                g_app->UpdateHoverFromCursor();
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
                TrackMouseEvent(&tme);
            }
            break;
        }

        case WM_MOUSELEAVE:
            if (g_app) {
                g_app->ClearHoverState();
                if (g_app->hoverTab != -1) {
                    g_app->hoverTab = -1;
                    RECT strip{ 0, g_app->S(76), g_app->S(560), g_app->S(116) };
                    InvalidateRect(hwnd, &strip, FALSE);
                }
            }
            return 0;

        case WM_CTLCOLORLISTBOX: {
            if (g_app) {
                HDC hdc = reinterpret_cast<HDC>(wParam);
                SetBkColor(hdc, TR(255, 255, 255));
                SetTextColor(hdc, TR(30, 38, 46));
                return reinterpret_cast<LRESULT>(g_app->hBrushCard);
            }
            break;
        }

        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN: {            HWND ctrl = reinterpret_cast<HWND>(lParam);
            if (g_app) {
                HDC hdc = reinterpret_cast<HDC>(wParam);
                wchar_t cls[32] = {};
                GetClassNameW(ctrl, cls, 32);
                if (_wcsicmp(cls, L"Edit") == 0) {
                    if (IsWindowEnabled(ctrl)) {
                        SetBkColor(hdc, TR(255, 255, 255));
                        SetTextColor(hdc, TR(30, 38, 46));
                        return reinterpret_cast<LRESULT>(g_app->hBrushCard);
                    } else {
                        SetBkColor(hdc, TR(242, 245, 248));
                        SetTextColor(hdc, TR(140, 148, 156));
                        return reinterpret_cast<LRESULT>(g_app->hBrushDisabledEdit);
                    }
                } else {
                    SetBkMode(hdc, TRANSPARENT);
                    SetTextColor(hdc, TR(30, 38, 46));
                    return reinterpret_cast<LRESULT>(g_app->IsCardChild(ctrl) ? g_app->hBrushCard : g_app->hBrushBg);
                }
            }
            break;
        }

        case WM_TIMER:
            if (wParam == IDT_TELEMETRY) {
                g_app->UpdateTelemetryUi();
            } else if (wParam == IDT_HOVER) {
                POINT cp{};
                RECT cr{};
                GetCursorPos(&cp);
                GetClientRect(hwnd, &cr);
                ScreenToClient(hwnd, &cp);
                if (IsWindowVisible(hwnd) && PtInRect(&cr, cp)) {
                    g_app->UpdateHoverFromCursor();
                }
            } else if (wParam == IDT_MARQUEE) {
                g_app->TickNowPlayingMarquee();
            }
            return 0;

        case WM_APP_SHOW_WINDOW:
            ShowWindow(hwnd, SW_SHOW);
            ShowWindow(hwnd, SW_RESTORE);
            SetForegroundWindow(hwnd);
            return 0;

        case WM_APP_LOG: {
            auto* text = reinterpret_cast<std::wstring*>(lParam);
            if (text) {
                g_app->AppendLog(*text);
                delete text;
            }
            return 0;
        }

        case WM_APP_STATE:
            g_app->UpdateRunStateUi(wParam != 0);
            return 0;

        case WM_APP_TRAY:
            if (lParam == WM_LBUTTONDBLCLK) {
                SendMessageW(hwnd, WM_APP_SHOW_WINDOW, 0, 0);
            } else if (lParam == WM_RBUTTONUP) {
                g_app->ShowTrayMenu();
            }
            return 0;

        case WM_COMMAND: {
            int id = LOWORD(wParam);
            int code = HIWORD(wParam);
            if (code == EN_SETFOCUS || code == EN_KILLFOCUS) {
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (lParam != 0 && g_app->IsOwnerDrawButtonId(id) && code != BN_CLICKED) {
                return 0;
            }
            if (code == BN_CLICKED && g_app->IsCustomCheckId(id)) {
                g_app->SetChecked(id, !g_app->IsChecked(id));
            }
            switch (id) {
                case IDC_RAD_SRC_LINEIN:
                case IDC_RAD_SRC_WIFI:
                case IDC_RAD_SRC_BT:
                    g_app->SetChecked(IDC_RAD_SRC_LINEIN, id == IDC_RAD_SRC_LINEIN);
                    g_app->SetChecked(IDC_RAD_SRC_WIFI,   id == IDC_RAD_SRC_WIFI);
                    g_app->SetChecked(IDC_RAD_SRC_BT,     id == IDC_RAD_SRC_BT);
                    g_app->SyncWirelessFieldsToUi(g_app->GetSelectedSource());
                    g_app->UpdateSourceControlStates();
                    g_app->UpdateTelemetryUi();
                    InvalidateRect(hwnd, nullptr, FALSE);
                    break;

                case IDC_BTN_APPLY_WIFI:
                    g_app->SyncUiToConfig();
                    SaveConfigIni(g_app->cfg);
                    if (g_app->engine.IsRunning()) {
                        g_app->engine.UpdateWifiLive(g_app->cfg);
                    }
                    g_app->UpdateTelemetryUi();
                    break;

                case IDC_BTN_BT_CONNECT:
                    g_app->engine.SendBtCommand("CONNECT");
                    break;

                case IDC_BTN_BT_PLAYPAUSE:
                case IDM_TRAY_BT_TOGGLE:
                    g_app->engine.SendBtCommand("TOGGLE");
                    break;

                case IDC_BTN_BT_NEXT:
                case IDM_TRAY_BT_NEXT:
                    g_app->engine.SendBtCommand("NEXT");
                    break;

                case IDC_BTN_BT_PREV:
                case IDM_TRAY_BT_PREV:
                    g_app->engine.SendBtCommand("PREV");
                    break;

                case IDC_BTN_REFRESH:
                    g_app->PopulateDevices();
                    g_app->AppendLog(L"Refreshed active audio endpoints.");
                    break;

                case IDC_CHK_DSP_EN:
                case IDC_CHK_LR_HS:
                    g_app->UpdateDspControlStates();
                    InvalidateRect(hwnd, nullptr, FALSE);
                    break;

                case IDC_BTN_BROWSE_LR:
                    g_app->BrowseEqFile(IDC_ED_LR_EQ);
                    break;
                case IDC_BTN_CLEAR_LR:
                    SetWindowTextW(g_app->Ctrl(IDC_ED_LR_EQ), L"");
                    break;
                case IDC_BTN_BROWSE_SUB:
                    g_app->BrowseEqFile(IDC_ED_SUB_EQ);
                    break;
                case IDC_BTN_CLEAR_SUB:
                    SetWindowTextW(g_app->Ctrl(IDC_ED_SUB_EQ), L"");
                    break;

                case IDC_BTN_RELOAD_DSP:
                case IDM_TRAY_RELOAD:
                    g_app->SyncUiToConfig();
                    SaveConfigIni(g_app->cfg);
                    if (g_app->engine.IsRunning()) {
                        g_app->engine.UpdateDspLive(g_app->cfg);
                    }
                    break;

                case IDC_BTN_SAVE:
                    g_app->SyncUiToConfig();
                    SaveConfigIni(g_app->cfg);
                    g_app->AppendLog(L"Settings saved to " + GetIniPath());
                    break;

                case IDC_BTN_START_STOP:
                case IDM_TRAY_TOGGLE:
                    if (g_app->engine.IsRunning()) {
                        g_app->engine.Stop();
                    } else {
                        g_app->SyncUiToConfig();
                        SaveConfigIni(g_app->cfg);
                        g_app->engine.Start(g_app->cfg);
                    }
                    break;

                case IDC_BTN_TRAY:
                    ShowWindow(hwnd, SW_HIDE);
                    break;

                case IDC_BTN_THEME:
                    g_app->ToggleTheme();
                    break;

                case IDC_BTN_CLOSE_APP:
                    SendMessageW(hwnd, WM_CLOSE, 0, 0);
                    break;

                case IDC_BTN_TASK: {
                    g_app->SyncUiToConfig();
                    SaveConfigIni(g_app->cfg);
                    std::wstring err;
                    if (g_app->taskInstalled) {
                        if (RemoveStartupTask(err)) {
                            g_app->AppendLog(L"Removed Task Scheduler startup task.");
                        } else {
                            g_app->AppendLog(L"Error: " + err);
                            MessageBoxW(hwnd, err.c_str(), kAppTitle, MB_ICONERROR);
                        }
                    } else {
                        if (InstallStartupTask(err)) {
                            g_app->AppendLog(L"Installed Task Scheduler startup task (runs --tray at logon, no 72h limit).");
                        } else {
                            g_app->AppendLog(L"Error: " + err);
                            MessageBoxW(hwnd, err.c_str(), kAppTitle, MB_ICONERROR);
                        }
                    }
                    g_app->RefreshTaskStatus();
                    break;
                }

                case IDM_TRAY_SHOW:
                    SendMessageW(hwnd, WM_APP_SHOW_WINDOW, 0, 0);
                    break;

                case IDM_TRAY_EXIT:
                    g_app->SyncUiToConfig();
                    SaveConfigIni(g_app->cfg);
                    g_app->engine.Stop();
                    g_app->RemoveTrayIcon();
                    DestroyWindow(hwnd);
                    break;
            }
            return 0;
        }

        case WM_CLOSE:
            if (g_app->cfg.closeToTray && g_app->engine.IsRunning()) {
                ShowWindow(hwnd, SW_HIDE);
                return 0;
            }
            g_app->SyncUiToConfig();
            SaveConfigIni(g_app->cfg);
            g_app->engine.Stop();
            g_app->RemoveTrayIcon();
            DestroyWindow(hwnd);
            return 0;

        case WM_DESTROY:
            KillTimer(hwnd, IDT_TELEMETRY);
            KillTimer(hwnd, IDT_MARQUEE);
            KillTimer(hwnd, IDT_HOVER);
            if (g_app->hIconRunLg)  DestroyIcon(g_app->hIconRunLg);
            if (g_app->hIconStopLg) DestroyIcon(g_app->hIconStopLg);
            if (g_app->hIconRunSm)  DestroyIcon(g_app->hIconRunSm);
            if (g_app->hIconStopSm) DestroyIcon(g_app->hIconStopSm);
            if (g_app->hFont)           DeleteObject(g_app->hFont);
            if (g_app->hBoldFont)       DeleteObject(g_app->hBoldFont);
            if (g_app->hTitleFont)      DeleteObject(g_app->hTitleFont);
            if (g_app->hSubFont)        DeleteObject(g_app->hSubFont);
            if (g_app->hMonoFont)       DeleteObject(g_app->hMonoFont);
            if (g_app->hIconFont)       DeleteObject(g_app->hIconFont);
            if (g_app->hIconFontLg)     DeleteObject(g_app->hIconFontLg);
            if (g_app->hBrushBg)           DeleteObject(g_app->hBrushBg);
            if (g_app->hBrushCard)         DeleteObject(g_app->hBrushCard);
            if (g_app->hBrushStatusBar)    DeleteObject(g_app->hBrushStatusBar);
            if (g_app->hBrushDisabledEdit) DeleteObject(g_app->hBrushDisabledEdit);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// ============================================================================
// CLI Support Helpers
// ============================================================================

static HANDLE g_cliStopEvent = nullptr;

BOOL WINAPI CliCtrlHandler(DWORD ctrlType) {
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_CLOSE_EVENT || ctrlType == CTRL_BREAK_EVENT) {
        if (g_cliStopEvent) SetEvent(g_cliStopEvent);
        return TRUE;
    }
    return FALSE;
}

void AttachParentConsoleForCli() {
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        FILE* fp = nullptr;
        freopen_s(&fp, "CONOUT$", "w", stdout);
        freopen_s(&fp, "CONOUT$", "w", stderr);
        std::wcout.clear();
        std::wcerr.clear();
    }
}

void PrintCliUsage() {
    std::wcout << L"\nLine-In Passthrough & 2.1 DSP\n"
               << L"Usage:\n"
               << L"  linein_passthrough.exe                        (Launch GUI)\n"
               << L"  linein_passthrough.exe --tray                 (Start minimized to tray & auto-start)\n"
               << L"  linein_passthrough.exe --list                 (List active audio devices)\n"
               << L"  linein_passthrough.exe --in \"Line\" --out \"Speakers\" [options]\n"
               << L"  linein_passthrough.exe --wifi --out \"Speakers\" [options]\n"
               << L"  linein_passthrough.exe --bt --out \"Speakers\" [options]\n\n"
               << L"CLI Options:\n"
               << L"  --wifi                  Use Wi-Fi Audio (UDP) input instead of WASAPI Line-In\n"
               << L"  --bt                    Use Bluetooth A2DP (WinUSB LDAC/aptX HD) input\n"
               << L"  --linein                Use WASAPI Line-In capture input\n"
               << L"  --udp-port <port>       Wi-Fi UDP listen port (default: 9090)\n"
               << L"  --wifi-buf <ms>         Wi-Fi jitter buffer target in ms (15..80, default: 30.0)\n"
               << L"  --wifi-trim <dB>        Wi-Fi input trim in dB before DSP (default: -14.0)\n"
               << L"  --bt-buf <ms>           Bluetooth A2DP jitter buffer in ms (10..100, default: 25.0)\n"
               << L"  --bt-trim <dB>          Bluetooth A2DP input trim in dB before DSP (default: 0.0)\n"
               << L"  --bt-no-autoconnect     Disable automatic Bluetooth reconnect on startup\n"
               << L"  --shared-in             Use Shared Mode capture instead of Exclusive Mode\n"
               << L"  --excl-out              Use WASAPI Exclusive Mode on output (bypasses EAPO-XT)\n"
               << L"  --dsp / --no-dsp        Enable or disable built-in 2.1 DSP\n"
               << L"  --xo <Hz>               LR4 crossover frequency (default: 80)\n"
               << L"  --sub-preamp <dB>       Subwoofer preamp gain in dB (default: 1.0)\n"
               << L"  --trim <dB>             Master headroom trim in dB (default: 0.0)\n"
               << L"  --lr-delay <ms>         LR speaker delay in ms (default: 3.75)\n"
               << L"  --sub-delay <ms>        Subwoofer delay in ms (default: 0.0)\n"
               << L"  --lr-hs <Hz> <dB>       Enable LR high-shelf filter (or --no-lr-hs)\n"
               << L"  --lr-eq <file.txt>      Path to EAPO/REW LR calibration file\n"
               << L"  --sub-eq <file.txt>     Path to EAPO/REW Sub calibration file\n"
               << L"  --hidden                Run CLI mode silently with no console output\n"
               << L"  --gui                   Force GUI open with CLI overrides applied\n";
    std::wcout.flush();
}

// ============================================================================
// Entry Point (Win32 Subsystem: GUI + CLI)
// ============================================================================

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int nCmdShow) {
    SetProcessDPIAware();

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);

    AppConfig cfg;
    LoadConfigIni(cfg);

    bool listOnly   = false;
    bool showHelp   = false;
    bool startTray  = false;
    bool forceGui   = false;
    bool hasInFlag  = false;
    bool hasOutFlag = false;
    bool hasWifiFlag = false;
    bool hasBtFlag   = false;

    for (int i = 1; i < argc; ++i) {
        std::wstring arg = argv[i];
        if (arg == L"--list") {
            listOnly = true;
        } else if (arg == L"--help" || arg == L"-h" || arg == L"/?") {
            showHelp = true;
        } else if (arg == L"--tray") {
            startTray = true;
        } else if (arg == L"--gui") {
            forceGui = true;
        } else if (arg == L"--hidden" || arg == L"--headless") {
            g_cliHidden = true;
        } else if (arg == L"--wifi") {
            cfg.inputSource = InputSource::WifiUdp;
            hasWifiFlag = true;
        } else if (arg == L"--bt") {
            cfg.inputSource = InputSource::BluetoothA2dp;
            hasBtFlag = true;
        } else if (arg == L"--linein") {
            cfg.inputSource = InputSource::LineIn;
        } else if (arg == L"--udp-port" && i + 1 < argc) {
            cfg.udpPort = std::clamp(static_cast<int>(std::llround(ParseDoubleSafe(argv[++i], 9090.0))), 1024, 65535);
        } else if (arg == L"--wifi-buf" && i + 1 < argc) {
            cfg.wifiBufferMs = std::clamp(ParseDoubleSafe(argv[++i], 30.0), 15.0, 80.0);
        } else if (arg == L"--wifi-trim" && i + 1 < argc) {
            cfg.wifiTrimDb = std::clamp(ParseDoubleSafe(argv[++i], -14.0), -60.0, 12.0);
        } else if (arg == L"--bt-buf" && i + 1 < argc) {
            cfg.btBufferMs = std::clamp(ParseDoubleSafe(argv[++i], 25.0), 10.0, 100.0);
        } else if (arg == L"--bt-trim" && i + 1 < argc) {
            cfg.btTrimDb = std::clamp(ParseDoubleSafe(argv[++i], 0.0), -60.0, 12.0);
        } else if (arg == L"--bt-no-autoconnect") {
            cfg.btAutoConnect = false;
        } else if (arg == L"--shared-in") {
            cfg.exclusiveIn = false;
        } else if (arg == L"--excl-in") {
            cfg.exclusiveIn = true;
        } else if (arg == L"--excl-out") {
            cfg.exclusiveOut = true;
        } else if (arg == L"--shared-out") {
            cfg.exclusiveOut = false;
        } else if (arg == L"--dsp") {
            cfg.dspEnabled = true;
        } else if (arg == L"--no-dsp") {
            cfg.dspEnabled = false;
        } else if (arg == L"--no-lr-hs") {
            cfg.lrHsEnabled = false;
        } else if (arg == L"--in" && i + 1 < argc) {
            cfg.inDevice = argv[++i];
            hasInFlag = true;
        } else if (arg == L"--out" && i + 1 < argc) {
            cfg.outDevice = argv[++i];
            hasOutFlag = true;
        } else if (arg == L"--xo" && i + 1 < argc) {
            cfg.crossoverHz = ParseDoubleSafe(argv[++i], cfg.crossoverHz);
        } else if (arg == L"--sub-preamp" && i + 1 < argc) {
            cfg.subPreampDb = ParseDoubleSafe(argv[++i], cfg.subPreampDb);
        } else if (arg == L"--trim" && i + 1 < argc) {
            cfg.masterTrimDb = ParseDoubleSafe(argv[++i], cfg.masterTrimDb);
        } else if (arg == L"--lr-delay" && i + 1 < argc) {
            cfg.lrDelayMs = ParseDoubleSafe(argv[++i], cfg.lrDelayMs);
        } else if (arg == L"--sub-delay" && i + 1 < argc) {
            cfg.subDelayMs = ParseDoubleSafe(argv[++i], cfg.subDelayMs);
        } else if (arg == L"--lr-hs" && i + 2 < argc) {
            cfg.lrHsEnabled = true;
            cfg.lrHsFreqHz  = ParseDoubleSafe(argv[++i], cfg.lrHsFreqHz);
            cfg.lrHsGainDb  = ParseDoubleSafe(argv[++i], cfg.lrHsGainDb);
        } else if (arg == L"--lr-eq" && i + 1 < argc) {
            cfg.lrEqFile = argv[++i];
        } else if (arg == L"--sub-eq" && i + 1 < argc) {
            cfg.subEqFile = argv[++i];
        }
    }
    LocalFree(argv);

    // 1. Handle --help or --list immediately in CLI
    if (showHelp || listOnly) {
        g_cliMode = true;
        AttachParentConsoleForCli();
        if (showHelp) {
            PrintCliUsage();
            return 0;
        }

        if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {
            ComPtr<IMMDeviceEnumerator> enumerator;
            if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                           __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(enumerator.Put())))) {
                std::wcout << L"\n=== Capture Devices (--in) ===\n";
                for (const auto& d : EnumerateDevices(enumerator.ptr, eCapture)) {
                    std::wcout << L"  " << d.name << L"\n";
                }
                std::wcout << L"\n=== Render Devices (--out) ===\n";
                for (const auto& d : EnumerateDevices(enumerator.ptr, eRender)) {
                    std::wcout << L"  " << d.name << L"\n";
                }
                std::wcout.flush();
            }
            CoUninitialize();
        }
        return 0;
    }

    // 2. CLI Headless Mode when --in / --out / --wifi / --bt are specified without --gui / --tray
    if ((hasInFlag || hasOutFlag || hasWifiFlag || hasBtFlag) && !forceGui && !startTray) {
        g_cliMode = true;
        if (!g_cliHidden) AttachParentConsoleForCli();

        g_cliStopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        SetConsoleCtrlHandler(CliCtrlHandler, TRUE);

        PassthroughEngine engine;
        engine.Start(cfg);
        if (!g_cliHidden) {
            std::wcout << L"Press Ctrl+C to stop.\n";
            std::wcout.flush();
        }
        WaitForSingleObject(g_cliStopEvent, INFINITE);
        engine.Stop();
        CloseHandle(g_cliStopEvent);
        return 0;
    }

    // 3. Single-instance check for GUI / Tray mode
    HANDLE hMutex = CreateMutexW(nullptr, TRUE, kMutexName);
    if (hMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND existing = FindWindowW(kAppClass, nullptr);
        if (existing) PostMessageW(existing, WM_APP_SHOW_WINDOW, 0, 0);
        CloseHandle(hMutex);
        return 0;
    }

    // 4. Launch Win32 GUI with GDI+
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    Gdiplus::GdiplusStartupInput gdiplusStartupInput{};
    ULONG_PTR gdiplusToken = 0;
    Gdiplus::GdiplusStartup(&gdiplusToken, &gdiplusStartupInput, nullptr);

    INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES };
    InitCommonControlsEx(&icc);

    GuiApp app;
    app.hInst = hInstance;
    app.cfg   = cfg;
    g_app     = &app;

    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = MainWndProc;
    wc.hInstance     = hInstance;
    wc.hIcon         = app.LoadAppIcon(IDI_APP_RUNNING, false);
    wc.hIconSm       = app.LoadAppIcon(IDI_APP_RUNNING, true);
    wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = kAppClass;
    RegisterClassExW(&wc);

    HDC hdc = GetDC(nullptr);
    int dpi = GetDeviceCaps(hdc, LOGPIXELSX);
    ReleaseDC(nullptr, hdc);

    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    RECT rc{ 0, 0, MulDiv(560, dpi, 96), MulDiv(618, dpi, 96) };
    AdjustWindowRectEx(&rc, style, FALSE, 0);

    HWND hwnd = CreateWindowExW(
        0, kAppClass, kAppTitle, style,
        CW_USEDEFAULT, CW_USEDEFAULT,
        rc.right - rc.left, rc.bottom - rc.top,
        nullptr, nullptr, hInstance, nullptr
    );

    if (!hwnd) {
        Gdiplus::GdiplusShutdown(gdiplusToken);
        CoUninitialize();
        if (hMutex) CloseHandle(hMutex);
        return 1;
    }

    if (startTray) {
        ShowWindow(hwnd, SW_HIDE);
        app.SyncUiToConfig();
        app.engine.Start(app.cfg);
    } else {
        ShowWindow(hwnd, nCmdShow);
        UpdateWindow(hwnd);
    }

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    Gdiplus::GdiplusShutdown(gdiplusToken);
    CoUninitialize();
    if (hMutex) CloseHandle(hMutex);
    return static_cast<int>(msg.wParam);
}
