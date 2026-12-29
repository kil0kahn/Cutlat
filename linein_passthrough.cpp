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
#include <avrt.h>
#include <functiondiscoverykeys_devpkey.h>
#include <mmreg.h>
#include <ksmedia.h>

#include "udp_receiver.h"
#include "bt_receiver.h"

#include <algorithm>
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
#include <vector>

#ifdef _MSC_VER
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "avrt.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")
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

// Control IDs
enum CtrlId {
    IDC_BTN_TAB_0 = 1000,
    IDC_BTN_TAB_1,
    IDC_BTN_TAB_2,
    IDC_ST_HEADER_ICON,
    IDC_ST_HEADER_TITLE,
    IDC_ST_HEADER_SUB,
    IDC_ED_HEADER_BADGE,

    IDC_ST_SEC_1,
    IDC_ST_SEC_2,
    IDC_ST_SEC_3,
    IDC_ST_SEC_4,
    IDC_ST_SEC_5,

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
        ComPtr<IAudioCaptureClient> capService;
        ComPtr<IAudioRenderClient>  renService;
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
            if (!m_btReceiver.Start(GetExeDir(), static_cast<double>(sampleRate),
                                    cfg.btBufferMs, cfg.btTrimDb, cfg.btAutoConnect, LogMsg)) {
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
// Win32 GUI Application State & Layout
// ============================================================================

struct GuiApp {
    HINSTANCE hInst = nullptr;
    HWND hwnd = nullptr;
    HFONT hFont = nullptr;
    HFONT hBoldFont = nullptr;
    HFONT hTitleFont = nullptr;
    HFONT hMonoFont = nullptr;
    HFONT hIconFont = nullptr;
    HFONT hIconFontLg = nullptr;
    HBRUSH hBrOuter  = nullptr; // #E9EDF2 (window frame & bottom bar)
    HBRUSH hBrPanel  = nullptr; // #F4F6F9 (tab panel interior)
    HBRUSH hBrSensor = nullptr; // #EBF2F9 (GPU-Z cool-tinted read-only sensor boxes)
    HBRUSH hBrHeader = nullptr; // #162231 (dark navy header matching app.ico)
    int dpi = 96;
    int activeTab = 0;
    HWND hoverCtrl = nullptr;
    bool btPlayingUi = false;

    HICON hIconRunLg  = nullptr;
    HICON hIconStopLg = nullptr;
    HICON hIconRunSm  = nullptr;
    HICON hIconStopSm = nullptr;

    std::vector<HWND> tabCtrls[3];

    NOTIFYICONDATAW nid{};
    bool trayAdded = false;
    bool taskInstalled = false;

    AppConfig cfg;
    PassthroughEngine engine;

    int S(int px) const { return MulDiv(px, dpi, 96); }

    HWND Ctrl(int id) const { return GetDlgItem(hwnd, id); }

    bool IsTabChild(HWND c) const {
        for (int t = 0; t < 3; ++t) {
            for (HWND h : tabCtrls[t]) {
                if (h == c) return true;
            }
        }
        return false;
    }

    bool IsTabButtonId(int id) const {
        return (id == IDC_BTN_TAB_0 || id == IDC_BTN_TAB_1 || id == IDC_BTN_TAB_2);
    }

    bool IsSensorEditId(int id) const {
        switch (id) {
            case IDC_ED_BT_TRACK:
            case IDC_ED_S_STATE:
            case IDC_ED_S_CODEC:
            case IDC_ED_S_BUF:
            case IDC_ED_S_DRIFT:
            case IDC_ED_S_VOL:
            case IDC_ED_S_GAP:
            case IDC_ED_S_LOST:
            case IDC_ED_S_UNDERRUN:
            case IDC_ED_S_OVERRUN:
            case IDC_ED_S_RATE:
            case IDC_ED_STATUS_TIP:
                return true;
            default:
                return false;
        }
    }

    bool IsSectionLabelId(int id) const {
        return (id == IDC_ST_SEC_1 || id == IDC_ST_SEC_2 || id == IDC_ST_SEC_3 ||
                id == IDC_ST_SEC_4 || id == IDC_ST_SEC_5);
    }

    std::wstring GetEditText(int id) const {
        HWND h = Ctrl(id);
        int len = GetWindowTextLengthW(h);
        if (len <= 0) return L"";
        std::wstring s(static_cast<size_t>(len), L'\0');
        GetWindowTextW(h, s.data(), len + 1);
        return s;
    }

    bool IsChecked(int id) const {
        return SendMessageW(Ctrl(id), BM_GETCHECK, 0, 0) == BST_CHECKED;
    }

    void SetChecked(int id, bool v) const {
        SendMessageW(Ctrl(id), BM_SETCHECK, v ? BST_CHECKED : BST_UNCHECKED, 0);
    }

    bool IsIconButtonId(int id) const {
        switch (id) {
            case IDC_BTN_START_STOP:
            case IDC_BTN_SAVE:
            case IDC_BTN_TRAY:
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
            case IDC_BTN_APPLY_WIFI:   return L"Apply Live: Immediately apply Buffer & Input Trim (clamping out-of-range values).";
            case IDC_BTN_BT_CONNECT:   return L"Bluetooth Connect: Manually reconnect A2DP stream to the last paired phone.";
            case IDC_BTN_BT_PREV:      return L"Previous Track: Send AVRCP Previous Track command to your phone.";
            case IDC_BTN_BT_PLAYPAUSE: return btPlayingUi ? L"Pause: Send AVRCP Pause command to your phone." : L"Play: Send AVRCP Play command to your phone.";
            case IDC_BTN_BT_NEXT:      return L"Next Track: Send AVRCP Next Track command to your phone.";
            case IDC_ED_BT_TRACK:      return L"Now Playing: Live track artist & title received from phone over AVRCP.";
            case IDC_ED_S_STATE:       return L"Link State: Current wireless receiver state (Listening / Ready / Buffering / Streaming).";
            case IDC_ED_S_CODEC:       return L"Codec / Source: Active Bluetooth codec & live bitrate, or Wi-Fi UDP sender IP.";
            case IDC_ED_S_BUF:         return L"Buffer Fill: Current jitter buffer level vs. target buffer in milliseconds.";
            case IDC_ED_S_DRIFT:       return L"Clock Drift: Adaptive Hermite resampler PI drift correction in parts-per-million.";
            case IDC_ED_S_VOL:         return L"BT Absolute Volume: Live AVRCP volume (0-100%) applied in 64-bit DSP.";
            case IDC_ED_S_GAP:         return L"Arrival Gap (Wi-Fi): Average / p99 / max UDP packet inter-arrival time in ms.";
            case IDC_ED_S_LOST:        return L"Lost / Late (Wi-Fi): Dropped or out-of-window UDP packets since stream start.";
            case IDC_ED_S_UNDERRUN:    return L"Underruns (U): Times buffer emptied during playback (target: 0; raise Buffer if climbing).";
            case IDC_ED_S_OVERRUN:     return L"Overruns (O): Times buffer exceeded max cap and trimmed excess frames (target: 0).";
            case IDC_ED_S_RATE:        return L"Source Rate: Incoming audio sample rate (48000 Hz matches Windows 1:1).";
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
            case IDC_CHK_CLOSE_TRAY:   return L"Close to Tray: Clicking window X hides to tray while running instead of exiting.";
            case IDC_ED_LOG:           return L"Session Log: Live diagnostic output from WASAPI, Wi-Fi UDP, and Bluetooth A2DP.";
            default:                   return L"Ready  |  Hover over any button or field for details.";
        }
    }

    void UpdateHoverControl(HWND target) {
        if (target == hoverCtrl) return;
        HWND prev = hoverCtrl;
        hoverCtrl = target;
        if (prev && IsWindow(prev)) {
            int pid = GetDlgCtrlID(prev);
            if (IsIconButtonId(pid) || IsTabButtonId(pid)) InvalidateRect(prev, nullptr, FALSE);
        }
        if (target && IsWindow(target)) {
            int tid = GetDlgCtrlID(target);
            if (IsIconButtonId(tid) || IsTabButtonId(tid)) InvalidateRect(target, nullptr, FALSE);
        }
        int id = (target && IsWindow(target)) ? GetDlgCtrlID(target) : 0;
        HWND stTip = Ctrl(IDC_ED_STATUS_TIP);
        if (stTip) {
            SetWindowTextW(stTip, GetControlTooltip(id));
        }
    }

    void DrawTabButton(const DRAWITEMSTRUCT* dis) const {
        if (!dis) return;
        HDC hdc = dis->hDC;
        RECT rc = dis->rcItem;
        int idx = static_cast<int>(dis->CtlID) - IDC_BTN_TAB_0;
        bool active  = (idx == activeTab);
        bool hovered = (!active && dis->hwndItem == hoverCtrl);

        COLORREF bg = active ? RGB(244, 246, 249) : (hovered ? RGB(232, 237, 243) : RGB(222, 227, 235));
        COLORREF border = RGB(196, 204, 214);

        HBRUSH hBg = CreateSolidBrush(bg);
        FillRect(hdc, &rc, hBg);
        DeleteObject(hBg);

        HPEN hPen = CreatePen(PS_SOLID, 1, border);
        HGDIOBJ oldPen = SelectObject(hdc, hPen);
        MoveToEx(hdc, rc.left, rc.bottom - 1, nullptr);
        LineTo(hdc, rc.left, rc.top);
        LineTo(hdc, rc.right - 1, rc.top);
        LineTo(hdc, rc.right - 1, rc.bottom);
        if (!active) {
            MoveToEx(hdc, rc.left, rc.bottom - 1, nullptr);
            LineTo(hdc, rc.right, rc.bottom - 1);
        }
        SelectObject(hdc, oldPen);
        DeleteObject(hPen);

        // Windows 10/11 crisp 2px blue top accent on active tab
        if (active) {
            RECT accent{ rc.left + 1, rc.top, rc.right - 1, rc.top + S(2) };
            HBRUSH hAcc = CreateSolidBrush(RGB(0, 120, 215));
            FillRect(hdc, &accent, hAcc);
            DeleteObject(hAcc);
        }

        const wchar_t* labels[3] = { L"Audio & Bridge", L"2.1 DSP & EQ", L"Log & Startup" };
        HGDIOBJ oldFont = SelectObject(hdc, active ? hBoldFont : hFont);
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, active ? RGB(20, 32, 48) : RGB(74, 85, 104));
        RECT tr = rc;
        tr.top += S(2);
        DrawTextW(hdc, labels[std::clamp(idx, 0, 2)], -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(hdc, oldFont);
    }

    void PaintBackground(HDC hdc) const {
        RECT client{};
        GetClientRect(hwnd, &client);

        // 1. Outer uniform light-slate background (#E9EDF2)
        FillRect(hdc, &client, hBrOuter);

        // 2. Dark navy GPU-Z header banner (#162231) matching app.ico
        RECT hdr{ 0, 0, client.right, S(50) };
        FillRect(hdc, &hdr, hBrHeader);
        RECT hdrLine{ 0, S(50), client.right, S(52) };
        HBRUSH hAccent = CreateSolidBrush(RGB(56, 189, 248)); // subtle cyan accent matching app.ico
        FillRect(hdc, &hdrLine, hAccent);
        DeleteObject(hAccent);

        // 3. Main Tab Panel card (#F4F6F9 with 1px #C4CCD6 border)
        RECT panel{ S(10), S(82), S(570), S(456) };
        FillRect(hdc, &panel, hBrPanel);

        HPEN hPen = CreatePen(PS_SOLID, 1, RGB(196, 204, 214));
        HGDIOBJ oldPen = SelectObject(hdc, hPen);
        HGDIOBJ oldBr  = SelectObject(hdc, GetStockObject(NULL_BRUSH));
        Rectangle(hdc, panel.left, panel.top, panel.right, panel.bottom);

        // 4. Clean GPU-Z horizontal section divider lines inside active tab
        HPEN hDiv = CreatePen(PS_SOLID, 1, RGB(214, 222, 232));
        SelectObject(hdc, hDiv);
        if (activeTab == 0) {
            MoveToEx(hdc, S(24), S(193), nullptr); LineTo(hdc, S(556), S(193));
            MoveToEx(hdc, S(24), S(268), nullptr); LineTo(hdc, S(556), S(268));
        } else if (activeTab == 1) {
            MoveToEx(hdc, S(24), S(132), nullptr); LineTo(hdc, S(556), S(132));
            MoveToEx(hdc, S(24), S(272), nullptr); LineTo(hdc, S(556), S(272));
        }
        SelectObject(hdc, oldPen);
        SelectObject(hdc, oldBr);
        DeleteObject(hDiv);
        DeleteObject(hPen);
    }

    void DrawIconButton(const DRAWITEMSTRUCT* dis) const {
        if (!dis) return;
        HDC hdc = dis->hDC;
        RECT rc = dis->rcItem;
        int id = static_cast<int>(dis->CtlID);

        bool disabled = (dis->itemState & ODS_DISABLED) != 0;
        bool pressed  = (dis->itemState & ODS_SELECTED) != 0;
        bool hovered  = (!disabled && dis->hwndItem == hoverCtrl);

        COLORREF bgColor     = disabled ? RGB(243, 243, 243) : (pressed ? RGB(204, 228, 247) : (hovered ? RGB(229, 241, 251) : RGB(251, 251, 251)));
        COLORREF borderColor = disabled ? RGB(204, 204, 204) : (pressed ? RGB(0, 84, 153)    : (hovered ? RGB(0, 120, 215)   : RGB(196, 196, 196)));

        const wchar_t* glyph = L"\uE73E";
        COLORREF glyphColor  = RGB(32, 32, 32);
        bool largeGlyph      = false;

        switch (id) {
            case IDC_BTN_START_STOP:
                largeGlyph = true;
                if (engine.IsRunning()) {
                    glyph = L"\uE71A"; // Stop square
                    glyphColor = RGB(196, 43, 28); // Fluent Red
                } else {
                    glyph = L"\uE768"; // Play triangle
                    glyphColor = RGB(16, 124, 16); // Fluent Green
                }
                break;
            case IDC_BTN_SAVE:
                largeGlyph = true;
                glyph = L"\uE74E"; // Floppy Save
                glyphColor = RGB(0, 103, 192);
                break;
            case IDC_BTN_TRAY:
                largeGlyph = true;
                glyph = L"\uE74B"; // Down / Hide to Tray
                break;
            case IDC_BTN_REFRESH:
                glyph = L"\uE72C"; // Refresh
                break;
            case IDC_BTN_APPLY_WIFI:
            case IDC_BTN_RELOAD_DSP:
                glyph = L"\uE73E"; // Checkmark Apply
                glyphColor = RGB(16, 124, 16);
                break;
            case IDC_BTN_BT_CONNECT:
                glyph = L"\uE702"; // Bluetooth
                glyphColor = RGB(0, 103, 192);
                break;
            case IDC_BTN_BT_PREV:
                glyph = L"\uE892"; // Previous
                break;
            case IDC_BTN_BT_PLAYPAUSE:
                glyph = btPlayingUi ? L"\uE769" : L"\uE768"; // Pause / Play
                break;
            case IDC_BTN_BT_NEXT:
                glyph = L"\uE893"; // Next
                break;
            case IDC_BTN_BROWSE_LR:
            case IDC_BTN_BROWSE_SUB:
                glyph = L"\uE8B7"; // Folder Open
                glyphColor = RGB(198, 134, 0);
                break;
            case IDC_BTN_CLEAR_LR:
            case IDC_BTN_CLEAR_SUB:
                glyph = L"\uE711"; // Clear X
                glyphColor = RGB(180, 40, 40);
                break;
            case IDC_BTN_TASK:
                glyph = taskInstalled ? L"\uE74D" : L"\uE823"; // Delete vs Schedule Clock
                glyphColor = taskInstalled ? RGB(180, 40, 40) : RGB(0, 103, 192);
                break;
            default:
                break;
        }
        if (disabled) glyphColor = RGB(160, 160, 160);

        HBRUSH hBg = CreateSolidBrush(bgColor);
        HPEN hPen  = CreatePen(PS_SOLID, 1, borderColor);
        HGDIOBJ oldBr  = SelectObject(hdc, hBg);
        HGDIOBJ oldPen = SelectObject(hdc, hPen);
        RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, S(4), S(4));
        SelectObject(hdc, oldPen);
        SelectObject(hdc, oldBr);
        DeleteObject(hPen);
        DeleteObject(hBg);

        HFONT useFont = largeGlyph ? hIconFontLg : hIconFont;
        HGDIOBJ oldFont = SelectObject(hdc, useFont);
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, glyphColor);
        RECT textRc = rc;
        if (pressed) OffsetRect(&textRc, 1, 1);
        DrawTextW(hdc, glyph, -1, &textRc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(hdc, oldFont);

        if ((dis->itemState & ODS_FOCUS) && !(dis->itemState & ODS_NOFOCUSRECT)) {
            RECT focusRc = rc;
            InflateRect(&focusRc, -3, -3);
            DrawFocusRect(hdc, &focusRc);
        }
    }

    HWND CreateCtrl(const wchar_t* cls, const wchar_t* text, DWORD style,
                    int x, int y, int w, int h, int id = 0, DWORD exStyle = 0,
                    HFONT customFont = nullptr, int tabPage = -1) {
        DWORD vis = (tabPage == -1 || tabPage == 0) ? WS_VISIBLE : 0;
        HWND c = CreateWindowExW(exStyle, cls, text, style | WS_CHILD | vis | WS_CLIPSIBLINGS,
                                 S(x), S(y), S(w), S(h), hwnd,
                                 reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hInst, nullptr);
        SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(customFont ? customFont : hFont), TRUE);
        if (tabPage >= 0 && tabPage < 3) {
            tabCtrls[tabPage].push_back(c);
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
            InvalidateRect(Ctrl(IDC_BTN_TAB_0 + t), nullptr, FALSE);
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
        SetChecked(IDC_CHK_CLOSE_TRAY, cfg.closeToTray);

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
        cfg.closeToTray  = IsChecked(IDC_CHK_CLOSE_TRAY);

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
        SendMessageW(Ctrl(IDC_ST_HEADER_ICON), STM_SETICON,
                     reinterpret_cast<WPARAM>(running ? hIconRunLg : hIconStopLg), 0);

        const wchar_t* badge = L"STOPPED";
        if (running) {
            InputSource src = engine.GetActiveSource();
            badge = (src == InputSource::BluetoothA2dp) ? L"ACTIVE: BT A2DP" :
                    (src == InputSource::WifiUdp)       ? L"ACTIVE: WI-FI UDP" :
                                                          L"ACTIVE: LINE-IN";
        }
        SetWindowTextW(Ctrl(IDC_ED_HEADER_BADGE), badge);
        InvalidateRect(Ctrl(IDC_ED_HEADER_BADGE), nullptr, TRUE);

        UpdateSourceControlStates();
        UpdateTelemetryUi();

        if (trayAdded) {
            nid.uFlags = NIF_ICON | NIF_TIP;
            nid.hIcon  = running ? hIconRunSm : hIconStopSm;
            wcscpy_s(nid.szTip, running ? L"Cutlat Audio Bridge (Running)" : L"Cutlat Audio Bridge (Stopped)");
            Shell_NotifyIconW(NIM_MODIFY, &nid);
        }
    }

    void SetSensor(int id, const std::wstring& val) const {
        HWND h = Ctrl(id);
        if (h) SetWindowTextW(h, val.c_str());
    }

    void UpdateTelemetryUi() {
        InputSource uiSrc = GetSelectedSource();
        if (!engine.IsRunning()) {
            SetSensor(IDC_ED_BT_TRACK, uiSrc == InputSource::BluetoothA2dp ? L"(Not connected)" : L"(Bluetooth A2DP inactive)");
            SetSensor(IDC_ED_S_STATE,    L"Stopped");
            SetSensor(IDC_ED_S_CODEC,    uiSrc == InputSource::WifiUdp ? L"PCM 16-bit (UDP)" : (uiSrc == InputSource::BluetoothA2dp ? L"LDAC / aptX HD" : L"WASAPI Line-In"));
            SetSensor(IDC_ED_S_BUF,      L"-");
            SetSensor(IDC_ED_S_DRIFT,    L"-");
            SetSensor(IDC_ED_S_VOL,      L"-");
            SetSensor(IDC_ED_S_GAP,      L"-");
            SetSensor(IDC_ED_S_LOST,     L"0 / 0");
            SetSensor(IDC_ED_S_UNDERRUN, L"0");
            SetSensor(IDC_ED_S_OVERRUN,  L"0");
            SetSensor(IDC_ED_S_RATE,     L"-");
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
            SetSensor(IDC_ED_BT_TRACK, trackText);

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

            SetSensor(IDC_ED_S_STATE,    stateStr);
            SetSensor(IDC_ED_S_CODEC,    t.codecInfo.empty() ? L"Idle" : t.codecInfo);
            SetSensor(IDC_ED_S_BUF,      bufOss.str());
            SetSensor(IDC_ED_S_DRIFT,    driftOss.str());
            SetSensor(IDC_ED_S_VOL,      std::to_wstring(t.avrcpVolumePct) + L"%");
            SetSensor(IDC_ED_S_GAP,      L"N/A (USB)");
            SetSensor(IDC_ED_S_LOST,     L"N/A");
            SetSensor(IDC_ED_S_UNDERRUN, std::to_wstring(t.underruns));
            SetSensor(IDC_ED_S_OVERRUN,  std::to_wstring(t.overruns));
            SetSensor(IDC_ED_S_RATE,     std::to_wstring(t.inSampleRate) + L" Hz");
            return;
        }

        SetSensor(IDC_ED_BT_TRACK, L"(Available in Bluetooth A2DP mode)");

        if (!engine.IsWifiSession()) {
            SetSensor(IDC_ED_S_STATE,    L"Streaming");
            SetSensor(IDC_ED_S_CODEC,    L"WASAPI Line-In (Direct)");
            SetSensor(IDC_ED_S_BUF,      L"Hardware");
            SetSensor(IDC_ED_S_DRIFT,    L"0 ppm");
            SetSensor(IDC_ED_S_VOL,      L"N/A");
            SetSensor(IDC_ED_S_GAP,      L"N/A");
            SetSensor(IDC_ED_S_LOST,     L"N/A");
            SetSensor(IDC_ED_S_UNDERRUN, L"0");
            SetSensor(IDC_ED_S_OVERRUN,  L"0");
            SetSensor(IDC_ED_S_RATE,     L"48000 Hz");
            return;
        }

        UdpTelemetry t = engine.GetUdpTelemetry();
        const wchar_t* stateStr = L"Stopped";
        switch (t.state) {
            case UdpTelemetry::State::Listening: stateStr = L"Listening"; break;
            case UdpTelemetry::State::Buffering: stateStr = L"Buffering"; break;
            case UdpTelemetry::State::Streaming: stateStr = L"Streaming"; break;
            case UdpTelemetry::State::Silent:    stateStr = L"Silent (DTX)"; break;
            default:                             stateStr = L"Stopped";   break;
        }

        std::wostringstream bufOss, driftOss, gapOss;
        bufOss   << std::fixed << std::setprecision(1) << t.bufferCurMs << L" / " << t.bufferTargetMs << L" ms";
        driftOss << std::showpos << std::fixed << std::setprecision(0) << t.driftPpm << std::noshowpos << L" ppm";
        gapOss   << std::fixed << std::setprecision(1) << t.arrivalAvgMs << L" / " << t.arrivalP99Ms << L" / " << t.arrivalMaxMs << L" ms";

        SetSensor(IDC_ED_S_STATE,    stateStr);
        SetSensor(IDC_ED_S_CODEC,    t.senderIp.empty() ? L"UDP PCM 48k/16b" : (L"UDP PCM (" + t.senderIp + L")"));
        SetSensor(IDC_ED_S_BUF,      bufOss.str());
        SetSensor(IDC_ED_S_DRIFT,    driftOss.str());
        SetSensor(IDC_ED_S_VOL,      L"App");
        SetSensor(IDC_ED_S_GAP,      gapOss.str());
        SetSensor(IDC_ED_S_LOST,     std::to_wstring(t.lostPackets) + L" / " + std::to_wstring(t.latePackets));
        SetSensor(IDC_ED_S_UNDERRUN, std::to_wstring(t.underruns));
        SetSensor(IDC_ED_S_OVERRUN,  std::to_wstring(t.overruns));
        SetSensor(IDC_ED_S_RATE,     L"48000 Hz");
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
        hTitleFont = CreateFontW(-MulDiv(11, dpi, 72), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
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

        hBrOuter  = CreateSolidBrush(RGB(233, 237, 242)); // #E9EDF2
        hBrPanel  = CreateSolidBrush(RGB(244, 246, 249)); // #F4F6F9
        hBrSensor = CreateSolidBrush(RGB(235, 242, 249)); // #EBF2F9
        hBrHeader = CreateSolidBrush(RGB(22, 34, 49));    // #162231

        // --- GPU-Z Style Dark-Navy Header Banner (y: 0..50) ---
        CreateCtrl(L"STATIC", L"", SS_ICON | SS_CENTERIMAGE, 12, 9, 32, 32, IDC_ST_HEADER_ICON);
        CreateCtrl(L"STATIC", L"Cutlat Audio Bridge & 2.1 DSP", 0, 52, 7, 340, 20, IDC_ST_HEADER_TITLE, 0, hTitleFont);
        CreateCtrl(L"STATIC", L"WASAPI Line-In  |  Wi-Fi UDP PCM  |  WinUSB LDAC / aptX HD", 0, 52, 28, 360, 16, IDC_ST_HEADER_SUB);
        CreateCtrl(L"EDIT", L"STOPPED", ES_READONLY | ES_CENTER, 424, 14, 146, 22, IDC_ED_HEADER_BADGE, WS_EX_CLIENTEDGE, hBoldFont);

        // --- Seamless Flat GPU-Z Tab Strip (y: 58..83) ---
        CreateCtrl(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 10, 58, 126, 25, IDC_BTN_TAB_0);
        CreateCtrl(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 138, 58, 118, 25, IDC_BTN_TAB_1);
        CreateCtrl(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 258, 58, 118, 25, IDC_BTN_TAB_2);

        // ====================================================================
        // TAB 0: Audio & Bridge (GPU-Z style structured fields + sensors)
        // ====================================================================
        CreateCtrl(L"STATIC", L"Input Source", 0, 24, 94, 92, 18, IDC_ST_SEC_1, 0, hBoldFont, 0);
        CreateCtrl(L"BUTTON", L"WASAPI Line-In", BS_AUTORADIOBUTTON | WS_GROUP | WS_TABSTOP, 122, 92, 114, 20, IDC_RAD_SRC_LINEIN, 0, nullptr, 0);
        CreateCtrl(L"BUTTON", L"Wi-Fi (UDP)", BS_AUTORADIOBUTTON | WS_TABSTOP, 242, 92, 94, 20, IDC_RAD_SRC_WIFI, 0, nullptr, 0);
        CreateCtrl(L"BUTTON", L"Bluetooth (LDAC / aptX)", BS_AUTORADIOBUTTON | WS_TABSTOP, 342, 92, 180, 20, IDC_RAD_SRC_BT, 0, nullptr, 0);

        CreateCtrl(L"STATIC", L"Capture Device", 0, 24, 122, 92, 18, 0, 0, nullptr, 0);
        CreateCtrl(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP | WS_GROUP, 122, 118, 396, 220, IDC_CB_INPUT, 0, nullptr, 0);
        CreateCtrl(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 524, 117, 32, 24, IDC_BTN_REFRESH, 0, nullptr, 0);

        CreateCtrl(L"STATIC", L"Output Device", 0, 24, 150, 92, 18, 0, 0, nullptr, 0);
        CreateCtrl(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 122, 146, 434, 220, IDC_CB_OUTPUT, 0, nullptr, 0);

        CreateCtrl(L"BUTTON", L"Exclusive Capture (~3 ms)", BS_AUTOCHECKBOX | WS_TABSTOP, 122, 172, 184, 18, IDC_CHK_EXCL_IN, 0, nullptr, 0);
        CreateCtrl(L"BUTTON", L"Exclusive Output (24-bit, bypasses EAPO)", BS_AUTOCHECKBOX | WS_TABSTOP, 312, 172, 246, 18, IDC_CHK_EXCL_OUT, 0, nullptr, 0);

        // Wireless Bridge Parameters (below divider y=193)
        CreateCtrl(L"STATIC", L"UDP Port", 0, 24, 204, 56, 18, 0, 0, nullptr, 0);
        CreateCtrl(L"EDIT", L"9090", ES_AUTOHSCROLL | WS_TABSTOP, 82, 201, 52, 22, IDC_ED_UDP_PORT, WS_EX_CLIENTEDGE, nullptr, 0);

        CreateCtrl(L"STATIC", L"Buffer (ms)", 0, 144, 204, 66, 18, 0, 0, nullptr, 0);
        CreateCtrl(L"EDIT", L"30.0", ES_AUTOHSCROLL | WS_TABSTOP, 212, 201, 48, 22, IDC_ED_WIFI_BUF, WS_EX_CLIENTEDGE, nullptr, 0);
        CreateCtrl(L"STATIC", L"(15-80 ms)", 0, 264, 204, 68, 18, IDC_ST_BUF_RANGE, 0, nullptr, 0);

        CreateCtrl(L"STATIC", L"Trim (dB)", 0, 342, 204, 56, 18, 0, 0, nullptr, 0);
        CreateCtrl(L"EDIT", L"-14.0", ES_AUTOHSCROLL | WS_TABSTOP, 400, 201, 52, 22, IDC_ED_WIFI_TRIM, WS_EX_CLIENTEDGE, nullptr, 0);

        CreateCtrl(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 524, 200, 32, 24, IDC_BTN_APPLY_WIFI, 0, nullptr, 0);

        // Bluetooth AVRCP Icon Controls + Now Playing field
        CreateCtrl(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 24, 234, 32, 24, IDC_BTN_BT_CONNECT, 0, nullptr, 0);
        CreateCtrl(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 62, 234, 32, 24, IDC_BTN_BT_PREV, 0, nullptr, 0);
        CreateCtrl(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 98, 234, 32, 24, IDC_BTN_BT_PLAYPAUSE, 0, nullptr, 0);
        CreateCtrl(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 134, 234, 32, 24, IDC_BTN_BT_NEXT, 0, nullptr, 0);
        CreateCtrl(L"EDIT", L"(Not connected)", ES_READONLY | ES_AUTOHSCROLL, 174, 235, 382, 22, IDC_ED_BT_TRACK, WS_EX_CLIENTEDGE, nullptr, 0);

        // GPU-Z Style Live Telemetry Sensor Grid (below divider y=268)
        CreateCtrl(L"STATIC", L"LIVE TELEMETRY (1 HZ)", 0, 24, 276, 200, 16, IDC_ST_SEC_2, 0, hBoldFont, 0);

        CreateCtrl(L"STATIC", L"Link State", 0, 24, 302, 76, 18, 0, 0, nullptr, 0);
        CreateCtrl(L"EDIT", L"Stopped", ES_READONLY | ES_CENTER, 104, 299, 118, 22, IDC_ED_S_STATE, WS_EX_CLIENTEDGE, hBoldFont, 0);

        CreateCtrl(L"STATIC", L"Codec / Source", 0, 234, 302, 86, 18, 0, 0, nullptr, 0);
        CreateCtrl(L"EDIT", L"-", ES_READONLY | ES_AUTOHSCROLL, 324, 299, 232, 22, IDC_ED_S_CODEC, WS_EX_CLIENTEDGE, nullptr, 0);

        CreateCtrl(L"STATIC", L"Buffer Fill", 0, 24, 332, 76, 18, 0, 0, nullptr, 0);
        CreateCtrl(L"EDIT", L"-", ES_READONLY | ES_CENTER, 104, 329, 118, 22, IDC_ED_S_BUF, WS_EX_CLIENTEDGE, nullptr, 0);

        CreateCtrl(L"STATIC", L"Clock Drift", 0, 234, 332, 86, 18, 0, 0, nullptr, 0);
        CreateCtrl(L"EDIT", L"-", ES_READONLY | ES_CENTER, 324, 329, 104, 22, IDC_ED_S_DRIFT, WS_EX_CLIENTEDGE, nullptr, 0);

        CreateCtrl(L"STATIC", L"BT Vol", 0, 440, 332, 42, 18, 0, 0, nullptr, 0);
        CreateCtrl(L"EDIT", L"-", ES_READONLY | ES_CENTER, 484, 329, 72, 22, IDC_ED_S_VOL, WS_EX_CLIENTEDGE, nullptr, 0);

        CreateCtrl(L"STATIC", L"Arrival Gap", 0, 24, 362, 76, 18, 0, 0, nullptr, 0);
        CreateCtrl(L"EDIT", L"-", ES_READONLY | ES_CENTER, 104, 359, 174, 22, IDC_ED_S_GAP, WS_EX_CLIENTEDGE, nullptr, 0);

        CreateCtrl(L"STATIC", L"Lost / Late", 0, 292, 362, 72, 18, 0, 0, nullptr, 0);
        CreateCtrl(L"EDIT", L"0 / 0", ES_READONLY | ES_CENTER, 368, 359, 188, 22, IDC_ED_S_LOST, WS_EX_CLIENTEDGE, nullptr, 0);

        CreateCtrl(L"STATIC", L"Underruns (U)", 0, 24, 392, 78, 18, 0, 0, nullptr, 0);
        CreateCtrl(L"EDIT", L"0", ES_READONLY | ES_CENTER, 104, 389, 118, 22, IDC_ED_S_UNDERRUN, WS_EX_CLIENTEDGE, nullptr, 0);

        CreateCtrl(L"STATIC", L"Overruns (O)", 0, 234, 392, 86, 18, 0, 0, nullptr, 0);
        CreateCtrl(L"EDIT", L"0", ES_READONLY | ES_CENTER, 324, 389, 104, 22, IDC_ED_S_OVERRUN, WS_EX_CLIENTEDGE, nullptr, 0);

        CreateCtrl(L"STATIC", L"Rate", 0, 440, 392, 42, 18, 0, 0, nullptr, 0);
        CreateCtrl(L"EDIT", L"-", ES_READONLY | ES_CENTER, 484, 389, 72, 22, IDC_ED_S_RATE, WS_EX_CLIENTEDGE, nullptr, 0);

        CreateCtrl(L"STATIC", L"Target: Keep Underruns (U) and Overruns (O) at 0 during steady playback.", 0, 24, 424, 532, 18, 0, 0, nullptr, 0);

        // ====================================================================
        // TAB 1: 2.1 DSP & EQ (64-bit LR4 Crossover, EAPO Calibration, Delay)
        // ====================================================================
        CreateCtrl(L"BUTTON", L"Enable Built-in 2.1 DSP (64-bit Double)", BS_AUTOCHECKBOX | WS_TABSTOP, 24, 94, 250, 20, IDC_CHK_DSP_EN, 0, hBoldFont, 1);
        CreateCtrl(L"STATIC", L"Maps stereo -> FL/FR High-Pass + Mono LFE Low-Pass on 5.1 output", 0, 24, 114, 520, 16, 0, 0, nullptr, 1);

        CreateCtrl(L"STATIC", L"CROSSOVER, GAIN & ALIGNMENT", 0, 24, 142, 260, 16, IDC_ST_SEC_3, 0, hBoldFont, 1);

        CreateCtrl(L"STATIC", L"Crossover (Hz)", 0, 24, 170, 92, 18, 0, 0, nullptr, 1);
        CreateCtrl(L"EDIT", L"80.0", ES_AUTOHSCROLL | WS_TABSTOP, 120, 167, 66, 22, IDC_ED_XO_HZ, WS_EX_CLIENTEDGE, nullptr, 1);

        CreateCtrl(L"STATIC", L"Sub Preamp (dB)", 0, 204, 170, 96, 18, 0, 0, nullptr, 1);
        CreateCtrl(L"EDIT", L"1.00", ES_AUTOHSCROLL | WS_TABSTOP, 304, 167, 66, 22, IDC_ED_SUB_PREAMP, WS_EX_CLIENTEDGE, nullptr, 1);

        CreateCtrl(L"STATIC", L"Master Trim (dB)", 0, 386, 170, 96, 18, 0, 0, nullptr, 1);
        CreateCtrl(L"EDIT", L"0.00", ES_AUTOHSCROLL | WS_TABSTOP, 486, 167, 66, 22, IDC_ED_MASTER_TRIM, WS_EX_CLIENTEDGE, nullptr, 1);

        CreateCtrl(L"STATIC", L"LR Delay (ms)", 0, 24, 202, 92, 18, 0, 0, nullptr, 1);
        CreateCtrl(L"EDIT", L"3.75", ES_AUTOHSCROLL | WS_TABSTOP, 120, 199, 66, 22, IDC_ED_LR_DELAY, WS_EX_CLIENTEDGE, nullptr, 1);

        CreateCtrl(L"STATIC", L"Sub Delay (ms)", 0, 204, 202, 96, 18, 0, 0, nullptr, 1);
        CreateCtrl(L"EDIT", L"0.00", ES_AUTOHSCROLL | WS_TABSTOP, 304, 199, 66, 22, IDC_ED_SUB_DELAY, WS_EX_CLIENTEDGE, nullptr, 1);

        CreateCtrl(L"BUTTON", L"LR High-Shelf", BS_AUTOCHECKBOX | WS_TABSTOP, 24, 234, 102, 20, IDC_CHK_LR_HS, 0, nullptr, 1);
        CreateCtrl(L"STATIC", L"Freq (Hz)", 0, 138, 236, 56, 18, 0, 0, nullptr, 1);
        CreateCtrl(L"EDIT", L"13000", ES_AUTOHSCROLL | WS_TABSTOP, 198, 233, 68, 22, IDC_ED_LR_HS_FREQ, WS_EX_CLIENTEDGE, nullptr, 1);
        CreateCtrl(L"STATIC", L"Gain (dB)", 0, 286, 236, 58, 18, 0, 0, nullptr, 1);
        CreateCtrl(L"EDIT", L"-5.00", ES_AUTOHSCROLL | WS_TABSTOP, 348, 233, 66, 22, IDC_ED_LR_HS_GAIN, WS_EX_CLIENTEDGE, nullptr, 1);

        CreateCtrl(L"STATIC", L"EAPO / REW CALIBRATION EQ FILES", 0, 24, 282, 280, 16, IDC_ST_SEC_4, 0, hBoldFont, 1);

        CreateCtrl(L"STATIC", L"LR EQ (.txt)", 0, 24, 310, 82, 18, 0, 0, nullptr, 1);
        CreateCtrl(L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, 110, 307, 372, 22, IDC_ED_LR_EQ, WS_EX_CLIENTEDGE, nullptr, 1);
        CreateCtrl(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 488, 306, 32, 24, IDC_BTN_BROWSE_LR, 0, nullptr, 1);
        CreateCtrl(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 524, 306, 32, 24, IDC_BTN_CLEAR_LR, 0, nullptr, 1);

        CreateCtrl(L"STATIC", L"Sub EQ (.txt)", 0, 24, 344, 82, 18, 0, 0, nullptr, 1);
        CreateCtrl(L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, 110, 341, 372, 22, IDC_ED_SUB_EQ, WS_EX_CLIENTEDGE, nullptr, 1);
        CreateCtrl(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 488, 340, 32, 24, IDC_BTN_BROWSE_SUB, 0, nullptr, 1);
        CreateCtrl(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 524, 340, 32, 24, IDC_BTN_CLEAR_SUB, 0, nullptr, 1);

        CreateCtrl(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 518, 412, 38, 28, IDC_BTN_RELOAD_DSP, 0, nullptr, 1);

        // ====================================================================
        // TAB 2: Log & Startup (Task Scheduler + Full Session Log)
        // ====================================================================
        CreateCtrl(L"STATIC", L"WINDOWS AUTO-START & SESSION LOG", 0, 24, 94, 300, 16, IDC_ST_SEC_5, 0, hBoldFont, 2);
        CreateCtrl(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 24, 118, 36, 26, IDC_BTN_TASK, 0, nullptr, 2);
        CreateCtrl(L"STATIC", L"Task Scheduler: Checking...", 0, 68, 123, 486, 18, IDC_ST_TASK_STATUS, 0, nullptr, 2);

        CreateCtrl(L"EDIT", L"", ES_MULTILINE | ES_AUTOVSCROLL | ES_READONLY | WS_VSCROLL,
                   24, 152, 532, 292, IDC_ED_LOG, WS_EX_CLIENTEDGE, hMonoFont, 2);

        // --- Persistent Bottom Icon Action Bar (y: 462..492) ---
        CreateCtrl(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 10, 462, 44, 30, IDC_BTN_START_STOP);
        CreateCtrl(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 60, 462, 44, 30, IDC_BTN_SAVE);
        CreateCtrl(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 110, 462, 44, 30, IDC_BTN_TRAY);
        CreateCtrl(L"BUTTON", L"Close to tray", BS_AUTOCHECKBOX | WS_TABSTOP, 168, 467, 106, 20, IDC_CHK_CLOSE_TRAY);
        CreateCtrl(L"STATIC", L"Cutlat v2.3", SS_RIGHT, 470, 469, 98, 18);

        // --- Bottom Sunken Hover-Tooltip Status Bar (y: 498..520) ---
        CreateCtrl(L"EDIT", L"Ready  |  Hover over any button or field for details.",
                   ES_READONLY | ES_AUTOHSCROLL, 10, 498, 560, 22, IDC_ED_STATUS_TIP, WS_EX_CLIENTEDGE);
    }
};

static GuiApp* g_app = nullptr;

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
            return 0;

        case WM_ERASEBKGND:
            return 1;

        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            if (g_app) g_app->PaintBackground(hdc);
            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_DRAWITEM: {
            auto* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
            if (g_app && dis && dis->CtlType == ODT_BUTTON) {
                int id = static_cast<int>(dis->CtlID);
                if (g_app->IsTabButtonId(id)) {
                    g_app->DrawTabButton(dis);
                    return TRUE;
                }
                if (g_app->IsIconButtonId(id)) {
                    g_app->DrawIconButton(dis);
                    return TRUE;
                }
            }
            break;
        }

        case WM_SETCURSOR: {
            if (g_app && LOWORD(lParam) == HTCLIENT) {
                HWND target = reinterpret_cast<HWND>(wParam);
                g_app->UpdateHoverControl(target);
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
                TrackMouseEvent(&tme);
            }
            break;
        }

        case WM_MOUSELEAVE:
            if (g_app) g_app->UpdateHoverControl(nullptr);
            return 0;

        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN: {
            if (!g_app) break;
            HDC hdc = reinterpret_cast<HDC>(wParam);
            HWND ctrl = reinterpret_cast<HWND>(lParam);
            int id = GetDlgCtrlID(ctrl);

            if (id == IDC_ST_HEADER_TITLE || id == IDC_ST_HEADER_SUB || id == IDC_ST_HEADER_ICON) {
                SetBkMode(hdc, OPAQUE);
                SetBkColor(hdc, RGB(22, 34, 49));
                SetTextColor(hdc, (id == IDC_ST_HEADER_SUB) ? RGB(176, 196, 218) : RGB(248, 250, 252));
                return reinterpret_cast<LRESULT>(g_app->hBrHeader);
            }
            if (id == IDC_ED_HEADER_BADGE) {
                SetBkMode(hdc, OPAQUE);
                SetBkColor(hdc, RGB(235, 242, 249));
                SetTextColor(hdc, g_app->engine.IsRunning() ? RGB(16, 124, 16) : RGB(74, 85, 104));
                return reinterpret_cast<LRESULT>(g_app->hBrSensor);
            }
            if (g_app->IsSensorEditId(id)) {
                SetBkMode(hdc, OPAQUE);
                SetBkColor(hdc, RGB(235, 242, 249));
                SetTextColor(hdc, RGB(20, 36, 54));
                return reinterpret_cast<LRESULT>(g_app->hBrSensor);
            }
            if (g_app->IsTabChild(ctrl)) {
                wchar_t cls[32] = {};
                GetClassNameW(ctrl, cls, 32);
                if (_wcsicmp(cls, L"Edit") != 0) {
                    SetBkMode(hdc, OPAQUE);
                    SetBkColor(hdc, RGB(244, 246, 249));
                    SetTextColor(hdc, g_app->IsSectionLabelId(id) ? RGB(26, 62, 104) : RGB(30, 41, 59));
                    return reinterpret_cast<LRESULT>(g_app->hBrPanel);
                }
            } else {
                wchar_t cls[32] = {};
                GetClassNameW(ctrl, cls, 32);
                if (_wcsicmp(cls, L"Edit") != 0) {
                    SetBkMode(hdc, OPAQUE);
                    SetBkColor(hdc, RGB(233, 237, 242));
                    SetTextColor(hdc, RGB(30, 41, 59));
                    return reinterpret_cast<LRESULT>(g_app->hBrOuter);
                }
            }
            break;
        }

        case WM_TIMER:
            if (wParam == IDT_TELEMETRY) {
                g_app->UpdateTelemetryUi();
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
            switch (id) {
                case IDC_BTN_TAB_0:
                case IDC_BTN_TAB_1:
                case IDC_BTN_TAB_2:
                    g_app->SwitchTab(id - IDC_BTN_TAB_0);
                    break;

                case IDC_RAD_SRC_LINEIN:
                case IDC_RAD_SRC_WIFI:
                case IDC_RAD_SRC_BT:
                    g_app->SyncWirelessFieldsToUi(g_app->GetSelectedSource());
                    g_app->UpdateSourceControlStates();
                    g_app->UpdateTelemetryUi();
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
            if (g_app->IsChecked(IDC_CHK_CLOSE_TRAY) && g_app->engine.IsRunning()) {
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
            if (g_app->hIconRunLg)  DestroyIcon(g_app->hIconRunLg);
            if (g_app->hIconStopLg) DestroyIcon(g_app->hIconStopLg);
            if (g_app->hIconRunSm)  DestroyIcon(g_app->hIconRunSm);
            if (g_app->hIconStopSm) DestroyIcon(g_app->hIconStopSm);
            if (g_app->hFont)       DeleteObject(g_app->hFont);
            if (g_app->hBoldFont)   DeleteObject(g_app->hBoldFont);
            if (g_app->hTitleFont)  DeleteObject(g_app->hTitleFont);
            if (g_app->hMonoFont)   DeleteObject(g_app->hMonoFont);
            if (g_app->hIconFont)   DeleteObject(g_app->hIconFont);
            if (g_app->hIconFontLg) DeleteObject(g_app->hIconFontLg);
            if (g_app->hBrOuter)    DeleteObject(g_app->hBrOuter);
            if (g_app->hBrPanel)    DeleteObject(g_app->hBrPanel);
            if (g_app->hBrSensor)   DeleteObject(g_app->hBrSensor);
            if (g_app->hBrHeader)   DeleteObject(g_app->hBrHeader);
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

    // 4. Launch Win32 GUI
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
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
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    wc.lpszClassName = kAppClass;
    RegisterClassExW(&wc);

    HDC hdc = GetDC(nullptr);
    int dpi = GetDeviceCaps(hdc, LOGPIXELSX);
    ReleaseDC(nullptr, hdc);

    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT rc{ 0, 0, MulDiv(580, dpi, 96), MulDiv(530, dpi, 96) };
    AdjustWindowRectEx(&rc, style, FALSE, 0);

    HWND hwnd = CreateWindowExW(
        0, kAppClass, kAppTitle, style,
        CW_USEDEFAULT, CW_USEDEFAULT,
        rc.right - rc.left, rc.bottom - rc.top,
        nullptr, nullptr, hInstance, nullptr
    );

    if (!hwnd) {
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

    CoUninitialize();
    if (hMutex) CloseHandle(hMutex);
    return static_cast<int>(msg.wParam);
}
