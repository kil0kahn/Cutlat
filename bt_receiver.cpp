#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <objbase.h>
#include <avrt.h>

#include "bt_receiver.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <sstream>
#include <utility>
#include <vector>

#ifdef _MSC_VER
#pragma comment(lib, "avrt.lib")
#endif

namespace {

constexpr uint32_t kCbtpFlagAudio = 0;
constexpr uint32_t kCbtpFlagReset = 1;

struct CbtpHeader {
    char     magic[4];
    uint32_t sampleRate;
    uint32_t frameCount;
    uint32_t flags;
};

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return L"";
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

bool ReadPipeExactOverlapped(HANDLE hPipe, HANDLE hStopEvent, void* dst, DWORD len) {
    uint8_t* p = static_cast<uint8_t*>(dst);
    DWORD remaining = len;

    HANDLE hIoEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!hIoEvent) return false;

    while (remaining > 0) {
        ResetEvent(hIoEvent);
        OVERLAPPED ov{};
        ov.hEvent = hIoEvent;

        DWORD bytesRead = 0;
        BOOL ok = ReadFile(hPipe, p, remaining, &bytesRead, &ov);
        if (!ok) {
            DWORD err = GetLastError();
            if (err == ERROR_IO_PENDING) {
                HANDLE waits[2] = { hStopEvent, hIoEvent };
                DWORD w = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
                if (w == WAIT_OBJECT_0) {
                    CancelIoEx(hPipe, &ov);
                    CloseHandle(hIoEvent);
                    return false;
                }
                if (!GetOverlappedResult(hPipe, &ov, &bytesRead, FALSE)) {
                    CloseHandle(hIoEvent);
                    return false;
                }
            } else {
                CloseHandle(hIoEvent);
                return false;
            }
        }
        if (bytesRead == 0) {
            CloseHandle(hIoEvent);
            return false;
        }
        p += bytesRead;
        remaining -= bytesRead;
    }

    CloseHandle(hIoEvent);
    return true;
}

} // namespace

BtReceiver::BtReceiver()
    : m_ringL(kRingCapacity, 0.0),
      m_ringR(kRingCapacity, 0.0) {}

BtReceiver::~BtReceiver() {
    Stop();
}

void BtReceiver::SetTargetBufferMs(double ms) {
    double clamped = std::clamp(ms, 10.0, 100.0);
    m_targetBufferMs.store(clamped, std::memory_order_relaxed);
}

void BtReceiver::SetTrimDb(double db) {
    double clamped = std::clamp(db, -60.0, 12.0);
    double gain = std::pow(10.0, clamped / 20.0);
    m_trimGain.store(gain, std::memory_order_relaxed);
}

bool BtReceiver::Start(const std::wstring& exeDir, double outSampleRate,
                       double targetBufferMs, double trimDb, bool autoConnect,
                       LogCallback logCb, VolumeCallback volCb) {
    Stop();

    m_outSampleRate = (outSampleRate > 0.0) ? outSampleRate : 48000.0;
    m_logCb = std::move(logCb);
    m_volCb = std::move(volCb);
    SetTargetBufferMs(targetBufferMs);
    SetTrimDb(trimDb);

    std::wstring helperPath = exeDir + L"\\aptxhd_sink.exe";
    if (GetFileAttributesW(helperPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        if (m_logCb) {
            m_logCb(L"[BT A2DP] Missing helper binary: " + helperPath);
        }
        return false;
    }

    // Reset ring, resampler, and telemetry state
    m_writePos.store(0, std::memory_order_relaxed);
    m_readPos.store(0, std::memory_order_relaxed);
    m_inSampleRate.store(48000, std::memory_order_relaxed);
    m_resetRequested.store(false, std::memory_order_relaxed);

    m_buffering = true;
    m_plcActive = false;
    m_plcFrames = 0;
    m_plcDecay = 1.0;
    std::memset(m_histL, 0, sizeof(m_histL));
    std::memset(m_histR, 0, sizeof(m_histR));
    m_frac = 0.0;
    m_avgFill = m_targetBufferMs.load(std::memory_order_relaxed) * 48.0;
    m_piIntegrator = 0.0;
    m_driftPpm = 0.0;
    m_avrcpSmoothGain = 1.0;
    m_piSampleCounter = 0;

    m_avrcpTargetGain.store(1.0, std::memory_order_relaxed);
    m_avrcpVolPct.store(100, std::memory_order_relaxed);
    m_isPlaying.store(false, std::memory_order_relaxed);
    m_streamActive.store(false, std::memory_order_relaxed);
    m_telemDriftPpm.store(0.0, std::memory_order_relaxed);
    m_underruns.store(0, std::memory_order_relaxed);
    m_overruns.store(0, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(m_telemMutex);
        m_codecInfo.clear();
        m_peerAddr.clear();
        m_nowPlaying.clear();
    }

    HANDLE hStop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!hStop) return false;
    m_hStopEvent = hStop;

    // 1. Create Named Pipe for 32-bit float stereo PCM before spawning helper
    std::wstring pipeShort = L"CutlatBtPcm_" + std::to_wstring(GetCurrentProcessId());
    std::wstring pipeFull  = L"\\\\.\\pipe\\" + pipeShort;

    HANDLE hAudioPipe = CreateNamedPipeW(
        pipeFull.c_str(),
        PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
        1,
        0,
        65536,
        0,
        nullptr
    );
    if (hAudioPipe == INVALID_HANDLE_VALUE) {
        if (m_logCb) m_logCb(L"[BT A2DP] Failed to create PCM named pipe.");
        Stop();
        return false;
    }
    m_hAudioPipe = hAudioPipe;

    // 2. Create stdout & stdin pipes for live telemetry and AVRCP media/connect commands
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE hStdoutRd = nullptr, hStdoutWr = nullptr;
    if (!CreatePipe(&hStdoutRd, &hStdoutWr, &sa, 0)) {
        Stop();
        return false;
    }
    SetHandleInformation(hStdoutRd, HANDLE_FLAG_INHERIT, 0);
    m_hStdoutRead = hStdoutRd;

    HANDLE hStdinRd = nullptr, hStdinWr = nullptr;
    if (!CreatePipe(&hStdinRd, &hStdinWr, &sa, 0)) {
        CloseHandle(hStdoutWr);
        Stop();
        return false;
    }
    SetHandleInformation(hStdinWr, HANDLE_FLAG_INHERIT, 0);
    m_hStdinWrite = hStdinWr;

    // 3. Create Job Object so helper is guaranteed to exit if Cutlat closes/crashes
    HANDLE hJob = CreateJobObjectW(nullptr, nullptr);
    if (hJob) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(hJob, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
        m_hJob = hJob;
    }

    // 4. Spawn aptxhd_sink.exe hidden with working directory = exeDir (keeps .tlv & firmware local)
    std::wstring cmdLine = L"\"" + helperPath + L"\" --pipe " + pipeShort;
    if (!autoConnect) {
        cmdLine += L" --no-autoconnect";
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = hStdoutWr;
    si.hStdError  = hStdoutWr;
    si.hStdInput  = hStdinRd;

    PROCESS_INFORMATION pi{};
    BOOL created = CreateProcessW(
        nullptr,
        cmdLine.data(),
        nullptr,
        nullptr,
        TRUE,
        CREATE_NO_WINDOW,
        nullptr,
        exeDir.c_str(),
        &si,
        &pi
    );
    CloseHandle(hStdoutWr);
    CloseHandle(hStdinRd);

    if (!created) {
        if (m_logCb) {
            m_logCb(L"[BT A2DP] Failed to launch aptxhd_sink.exe (err " + std::to_wstring(GetLastError()) + L").");
        }
        Stop();
        return false;
    }

    if (hJob) {
        AssignProcessToJobObject(hJob, pi.hProcess);
    }
    CloseHandle(pi.hThread);
    m_hChildProc = pi.hProcess;

    m_stopRequested.store(false, std::memory_order_release);
    m_state.store(static_cast<int>(BtTelemetry::State::Starting), std::memory_order_relaxed);
    m_running.store(true, std::memory_order_release);

    if (m_logCb) {
        std::wostringstream oss;
        oss << L"[BT A2DP] Launched WinUSB LDAC/aptX HD sink | Buffer: "
            << std::fixed << std::setprecision(1) << m_targetBufferMs.load(std::memory_order_relaxed)
            << L" ms | Trim: " << trimDb << L" dB";
        m_logCb(oss.str());
    }

    m_pipeThread   = std::thread(&BtReceiver::PipeRecvLoop, this);
    m_stdoutThread = std::thread(&BtReceiver::StdoutReadLoop, this);
    return true;
}

void BtReceiver::Stop() {
    m_stopRequested.store(true, std::memory_order_release);

    if (m_hStopEvent) {
        SetEvent(static_cast<HANDLE>(m_hStopEvent));
    }

    // Terminate helper process first so stdout/audio pipes unblock immediately
    if (m_hChildProc) {
        TerminateProcess(static_cast<HANDLE>(m_hChildProc), 0);
        WaitForSingleObject(static_cast<HANDLE>(m_hChildProc), 1500);
        CloseHandle(static_cast<HANDLE>(m_hChildProc));
        m_hChildProc = nullptr;
    }
    if (m_hJob) {
        CloseHandle(static_cast<HANDLE>(m_hJob));
        m_hJob = nullptr;
    }

    if (m_hAudioPipe) {
        CancelIoEx(static_cast<HANDLE>(m_hAudioPipe), nullptr);
    }

    if (m_pipeThread.joinable()) m_pipeThread.join();
    if (m_stdoutThread.joinable()) m_stdoutThread.join();

    if (m_hAudioPipe) {
        DisconnectNamedPipe(static_cast<HANDLE>(m_hAudioPipe));
        CloseHandle(static_cast<HANDLE>(m_hAudioPipe));
        m_hAudioPipe = nullptr;
    }
    if (m_hStdoutRead) {
        CloseHandle(static_cast<HANDLE>(m_hStdoutRead));
        m_hStdoutRead = nullptr;
    }
    {
        std::lock_guard<std::mutex> lk(m_stdinMutex);
        if (m_hStdinWrite) {
            CloseHandle(static_cast<HANDLE>(m_hStdinWrite));
            m_hStdinWrite = nullptr;
        }
    }
    if (m_hStopEvent) {
        CloseHandle(static_cast<HANDLE>(m_hStopEvent));
        m_hStopEvent = nullptr;
    }

    m_running.store(false, std::memory_order_release);
    m_streamActive.store(false, std::memory_order_relaxed);
    m_isPlaying.store(false, std::memory_order_relaxed);
    m_state.store(static_cast<int>(BtTelemetry::State::Stopped), std::memory_order_relaxed);
}

void BtReceiver::SendCommand(const char* cmd) {
    if (!cmd || !cmd[0]) return;
    std::lock_guard<std::mutex> lk(m_stdinMutex);
    if (!m_hStdinWrite) return;
    std::string line(cmd);
    line.push_back('\n');
    DWORD written = 0;
    WriteFile(static_cast<HANDLE>(m_hStdinWrite), line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
}

void BtReceiver::HandleStatusLine(const std::string& line) {
    if (line.empty()) return;

    const std::string prefix = "BT_STATUS: ";
    if (line.rfind(prefix, 0) == 0) {
        std::string payload = line.substr(prefix.size());
        if (payload.rfind("READY", 0) == 0) {
            m_state.store(static_cast<int>(BtTelemetry::State::Ready), std::memory_order_relaxed);
            if (m_logCb) m_logCb(L"[BT A2DP] " + Utf8ToWide(payload));
        } else if (payload.rfind("CONNECTED ", 0) == 0) {
            std::wstring peer = Utf8ToWide(payload.substr(10));
            {
                std::lock_guard<std::mutex> lk(m_telemMutex);
                m_peerAddr = peer;
            }
            m_state.store(static_cast<int>(BtTelemetry::State::Connected), std::memory_order_relaxed);
            if (m_logCb) m_logCb(L"[BT A2DP] Connected: " + peer);
        } else if (payload.rfind("CODEC ", 0) == 0) {
            std::wstring info = Utf8ToWide(payload.substr(6));
            {
                std::lock_guard<std::mutex> lk(m_telemMutex);
                m_codecInfo = info;
            }
            if (m_logCb) m_logCb(L"[BT A2DP] Codec: " + info);
        } else if (payload.rfind("STREAMING", 0) == 0) {
            m_streamActive.store(true, std::memory_order_relaxed);
            m_isPlaying.store(true, std::memory_order_relaxed);
            m_state.store(static_cast<int>(BtTelemetry::State::Streaming), std::memory_order_relaxed);
        } else if (payload.rfind("PAUSED", 0) == 0) {
            m_streamActive.store(false, std::memory_order_relaxed);
            m_isPlaying.store(false, std::memory_order_relaxed);
            m_resetRequested.store(true, std::memory_order_release);
            m_state.store(static_cast<int>(BtTelemetry::State::Paused), std::memory_order_relaxed);
        } else if (payload.rfind("PLAYSTATE ", 0) == 0) {
            bool playing = (payload.substr(10) == "Playing");
            m_isPlaying.store(playing, std::memory_order_relaxed);
        } else if (payload.rfind("TRACK ", 0) == 0) {
            std::wstring track = Utf8ToWide(payload.substr(6));
            std::lock_guard<std::mutex> lk(m_telemMutex);
            m_nowPlaying = track;
        } else if (payload.rfind("VOL ", 0) == 0) {
            int vol = std::clamp(std::atoi(payload.substr(4).c_str()), 0, 127);
            int pct = (vol * 100 + 63) / 127;
            m_avrcpVolPct.store(pct, std::memory_order_relaxed);
            bool appliedHw = (m_volCb && m_volCb(vol));
            if (appliedHw) {
                // Controlled via Windows IAudioEndpointVolume; keep 64-bit DSP at unity (no double attenuation)
                m_avrcpTargetGain.store(1.0, std::memory_order_relaxed);
            } else {
                double norm = static_cast<double>(vol) / 127.0;
                double gain = (vol == 0) ? 0.0 : (norm * norm);
                m_avrcpTargetGain.store(gain, std::memory_order_relaxed);
            }
        } else if (payload.rfind("DISCONNECTED", 0) == 0) {
            m_streamActive.store(false, std::memory_order_relaxed);
            m_isPlaying.store(false, std::memory_order_relaxed);
            m_resetRequested.store(true, std::memory_order_release);
            m_avrcpVolPct.store(100, std::memory_order_relaxed);
            m_avrcpTargetGain.store(1.0, std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> lk(m_telemMutex);
                m_codecInfo.clear();
                m_peerAddr.clear();
                m_nowPlaying.clear();
            }
            m_state.store(static_cast<int>(BtTelemetry::State::Ready), std::memory_order_relaxed);
            if (m_logCb) m_logCb(L"[BT A2DP] Disconnected (ready for reconnect).");
        }
        return;
    }

    if (m_logCb) {
        m_logCb(L"[BT] " + Utf8ToWide(line));
    }
}

void BtReceiver::StdoutReadLoop() {
    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    HANDLE hRead = static_cast<HANDLE>(m_hStdoutRead);
    char buf[512];
    std::string pending;

    while (!m_stopRequested.load(std::memory_order_acquire)) {
        DWORD bytesRead = 0;
        if (!ReadFile(hRead, buf, sizeof(buf), &bytesRead, nullptr) || bytesRead == 0) {
            break;
        }
        pending.append(buf, bytesRead);
        size_t nl = 0;
        while ((nl = pending.find('\n')) != std::string::npos) {
            std::string line = pending.substr(0, nl);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            HandleStatusLine(line);
            pending.erase(0, nl + 1);
        }
    }
    if (SUCCEEDED(hrCom)) CoUninitialize();
}

void BtReceiver::PushFloatFrames(const float* lr, uint32_t frames) {
    if (frames == 0 || !lr) return;

    uint64_t w = m_writePos.load(std::memory_order_relaxed);
    uint64_t r = m_readPos.load(std::memory_order_acquire);
    uint64_t used = w - r;

    if (used + frames >= kRingCapacity) {
        m_overruns.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    for (uint32_t i = 0; i < frames; ++i) {
        size_t idx = static_cast<size_t>((w + i) & kRingMask);
        m_ringL[idx] = static_cast<double>(lr[i * 2]);
        m_ringR[idx] = static_cast<double>(lr[i * 2 + 1]);
    }
    m_writePos.store(w + frames, std::memory_order_release);
}

void BtReceiver::PipeRecvLoop() {
    DWORD taskIndex = 0;
    HANDLE hMmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);

    HANDLE hPipe = static_cast<HANDLE>(m_hAudioPipe);
    HANDLE hStop = static_cast<HANDLE>(m_hStopEvent);
    std::vector<float> pcmBuf(8192);

    while (!m_stopRequested.load(std::memory_order_acquire)) {
        HANDLE hConnEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!hConnEvt) break;

        OVERLAPPED ov{};
        ov.hEvent = hConnEvt;
        BOOL connected = ConnectNamedPipe(hPipe, &ov);
        if (!connected) {
            DWORD err = GetLastError();
            if (err == ERROR_IO_PENDING) {
                HANDLE waits[2] = { hStop, hConnEvt };
                DWORD w = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
                if (w == WAIT_OBJECT_0) {
                    CancelIoEx(hPipe, &ov);
                    CloseHandle(hConnEvt);
                    break;
                }
                DWORD dummy = 0;
                connected = GetOverlappedResult(hPipe, &ov, &dummy, FALSE);
            } else if (err == ERROR_PIPE_CONNECTED) {
                connected = TRUE;
            }
        }
        CloseHandle(hConnEvt);

        if (!connected) break;

        while (!m_stopRequested.load(std::memory_order_acquire)) {
            CbtpHeader hdr{};
            if (!ReadPipeExactOverlapped(hPipe, hStop, &hdr, static_cast<DWORD>(sizeof(hdr)))) {
                break;
            }
            if (hdr.magic[0] != 'C' || hdr.magic[1] != 'B' ||
                hdr.magic[2] != 'T' || hdr.magic[3] != 'P') {
                break;
            }

            if (hdr.sampleRate >= 8000 && hdr.sampleRate <= 192000) {
                m_inSampleRate.store(hdr.sampleRate, std::memory_order_relaxed);
            }

            if (hdr.flags & kCbtpFlagReset) {
                m_streamActive.store(false, std::memory_order_relaxed);
                m_resetRequested.store(true, std::memory_order_release);
                continue;
            }

            if (hdr.frameCount > 0 && hdr.frameCount <= 8192) {
                if (pcmBuf.size() < static_cast<size_t>(hdr.frameCount) * 2) {
                    pcmBuf.resize(static_cast<size_t>(hdr.frameCount) * 2);
                }
                DWORD payloadBytes = hdr.frameCount * 2 * sizeof(float);
                if (!ReadPipeExactOverlapped(hPipe, hStop, pcmBuf.data(), payloadBytes)) {
                    break;
                }
                m_streamActive.store(true, std::memory_order_relaxed);
                PushFloatFrames(pcmBuf.data(), hdr.frameCount);
            }
        }

        DisconnectNamedPipe(hPipe);
    }

    if (hMmcss) AvRevertMmThreadCharacteristics(hMmcss);
}

bool BtReceiver::PopRingFrame(double& l, double& r) {
    uint64_t rPos = m_readPos.load(std::memory_order_relaxed);
    uint64_t wPos = m_writePos.load(std::memory_order_acquire);
    if (rPos >= wPos) return false;

    size_t idx = static_cast<size_t>(rPos & kRingMask);
    l = m_ringL[idx];
    r = m_ringR[idx];
    m_readPos.store(rPos + 1, std::memory_order_release);
    return true;
}

void BtReceiver::UpdatePiController(size_t currentFillFrames, double inSr) {
    double targetFrames = m_targetBufferMs.load(std::memory_order_relaxed) * (inSr / 1000.0);
    m_avgFill += 0.02 * (static_cast<double>(currentFillFrames) - m_avgFill);
    double err = m_avgFill - targetFrames;

    constexpr double kKp = 0.25;
    constexpr double kKi = 0.004;
    m_piIntegrator = std::clamp(m_piIntegrator + kKi * err, -2000.0, 2000.0);
    m_driftPpm = std::clamp(kKp * err + m_piIntegrator, -2500.0, 2500.0);
    m_telemDriftPpm.store(m_driftPpm, std::memory_order_relaxed);
}

void BtReceiver::PullFrame(double& outL, double& outR) {
    if (m_resetRequested.exchange(false, std::memory_order_acq_rel)) {
        uint64_t w = m_writePos.load(std::memory_order_acquire);
        m_readPos.store(w, std::memory_order_release);
        m_buffering = true;
        m_plcActive = false;
        m_plcFrames = 0;
        m_plcDecay = 1.0;
    }

    double inSr = static_cast<double>(m_inSampleRate.load(std::memory_order_relaxed));
    if (inSr <= 0.0) inSr = 48000.0;

    uint64_t rPos = m_readPos.load(std::memory_order_relaxed);
    uint64_t wPos = m_writePos.load(std::memory_order_acquire);
    uint64_t avail = (wPos >= rPos) ? (wPos - rPos) : 0;

    double targetMs = m_targetBufferMs.load(std::memory_order_relaxed);
    uint64_t targetFrames = static_cast<uint64_t>(targetMs * (inSr / 1000.0));
    if (targetFrames < 240) targetFrames = 240;

    uint64_t maxAllowed = targetFrames + static_cast<uint64_t>(inSr * 0.06); // +60 ms cap
    if (avail > maxAllowed) {
        uint64_t drop = avail - (targetFrames + 240);
        m_readPos.store(rPos + drop, std::memory_order_release);
        rPos += drop;
        avail = wPos - rPos;
        m_overruns.fetch_add(1, std::memory_order_relaxed);
    }

    if (m_buffering) {
        if (avail < targetFrames + 4) {
            if (m_plcDecay > 1e-4) {
                m_plcDecay *= 0.992;
                double trim = m_trimGain.load(std::memory_order_relaxed);
                outL = m_histL[3] * m_plcDecay * trim;
                outR = m_histR[3] * m_plcDecay * trim;
            } else {
                outL = 0.0;
                outR = 0.0;
            }
            if (m_streamActive.load(std::memory_order_relaxed)) {
                m_state.store(static_cast<int>(BtTelemetry::State::Buffering), std::memory_order_relaxed);
            }
            return;
        }

        for (int i = 0; i < 4; ++i) {
            PopRingFrame(m_histL[i], m_histR[i]);
        }
        m_frac = 0.0;
        m_buffering = false;
        m_plcActive = false;
        m_plcFrames = 0;
        m_plcDecay = 1.0;
        m_avgFill = static_cast<double>(avail - 4);
        m_piIntegrator = 0.0;
        m_driftPpm = 0.0;
        m_telemDriftPpm.store(0.0, std::memory_order_relaxed);
    }

    if (++m_piSampleCounter >= 480) {
        m_piSampleCounter = 0;
        UpdatePiController(static_cast<size_t>(avail), inSr);
    }

    double nominalStep = inSr / m_outSampleRate;
    double step = nominalStep * (1.0 + m_driftPpm * 1e-6);
    m_frac += step;

    while (m_frac >= 1.0) {
        m_frac -= 1.0;

        double nextL = 0.0, nextR = 0.0;
        if (PopRingFrame(nextL, nextR)) {
            m_plcActive = false;
            m_plcFrames = 0;
            m_plcDecay = 1.0;
        } else {
            if (!m_plcActive) {
                m_plcActive = true;
                m_plcFrames = 0;
                if (m_streamActive.load(std::memory_order_relaxed)) {
                    m_underruns.fetch_add(1, std::memory_order_relaxed);
                }
            }
            ++m_plcFrames;
            m_plcDecay *= 0.996;
            nextL = m_histL[3] * m_plcDecay;
            nextR = m_histR[3] * m_plcDecay;

            if (m_plcFrames >= 480) {
                m_buffering = true;
                break;
            }
        }

        m_histL[0] = m_histL[1];
        m_histL[1] = m_histL[2];
        m_histL[2] = m_histL[3];
        m_histL[3] = nextL;

        m_histR[0] = m_histR[1];
        m_histR[1] = m_histR[2];
        m_histR[2] = m_histR[3];
        m_histR[3] = nextR;
    }

    if (m_streamActive.load(std::memory_order_relaxed)) {
        m_state.store(static_cast<int>(BtTelemetry::State::Streaming), std::memory_order_relaxed);
    }

    double l = Hermite4(m_histL[0], m_histL[1], m_histL[2], m_histL[3], m_frac);
    double r = Hermite4(m_histR[0], m_histR[1], m_histR[2], m_histR[3], m_frac);

    // Smooth click-free 64-bit AVRCP Absolute Volume + BT Trim applied before 2.1 DSP
    double targetVolGain = m_avrcpTargetGain.load(std::memory_order_relaxed);
    m_avrcpSmoothGain += (targetVolGain - m_avrcpSmoothGain) * 0.005;
    double totalGain = m_trimGain.load(std::memory_order_relaxed) * m_avrcpSmoothGain;
    outL = std::clamp(l * totalGain, -1.0, 1.0);
    outR = std::clamp(r * totalGain, -1.0, 1.0);
}

BtTelemetry BtReceiver::GetTelemetry() const {
    BtTelemetry t;
    t.state          = static_cast<BtTelemetry::State>(m_state.load(std::memory_order_relaxed));
    t.bufferTargetMs = m_targetBufferMs.load(std::memory_order_relaxed);
    t.driftPpm       = m_telemDriftPpm.load(std::memory_order_relaxed);
    t.inSampleRate   = m_inSampleRate.load(std::memory_order_relaxed);
    t.underruns      = m_underruns.load(std::memory_order_relaxed);
    t.overruns       = m_overruns.load(std::memory_order_relaxed);
    t.avrcpVolumePct = m_avrcpVolPct.load(std::memory_order_relaxed);
    t.isPlaying      = m_isPlaying.load(std::memory_order_relaxed);

    uint64_t w = m_writePos.load(std::memory_order_acquire);
    uint64_t r = m_readPos.load(std::memory_order_acquire);
    uint64_t fill = (w >= r) ? (w - r) : 0;
    double sr = (t.inSampleRate > 0) ? static_cast<double>(t.inSampleRate) : 48000.0;
    t.bufferCurMs = static_cast<double>(fill) * 1000.0 / sr;

    {
        std::lock_guard<std::mutex> lk(m_telemMutex);
        t.codecInfo  = m_codecInfo;
        t.peerAddr   = m_peerAddr;
        t.nowPlaying = m_nowPlaying;
    }
    return t;
}
