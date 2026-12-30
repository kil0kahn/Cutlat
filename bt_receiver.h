#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// Cutlat Bluetooth A2DP Receiver (managed aptxhd_sink.exe + 32-bit float Named Pipe bridge)
// - Launches aptxhd_sink.exe hidden in <exeDir> with --pipe CutlatBtPcm
// - Receives 32-bit float stereo PCM ("CBTP") at 44.1 / 48 kHz into a lock-free SPSC ring buffer
// - 4-point Hermite cubic resampler with gentle PI clock-drift lock (+/- 2500 ppm)
// - Smooth exponential-decay PLC on brief underruns
// - 64-bit double BT input trim applied prior to 2.1 DSP
// - Parses live BT_STATUS telemetry (codec, bitrate, sample rate, connection state)

struct BtTelemetry {
    enum class State {
        Stopped,
        Starting,
        Ready,
        Connected,
        Buffering,
        Streaming,
        Paused
    };

    State state           = State::Stopped;
    double bufferCurMs    = 0.0;
    double bufferTargetMs = 25.0;
    double driftPpm       = 0.0;
    uint32_t inSampleRate = 48000;
    uint64_t underruns    = 0;
    uint64_t overruns     = 0;
    int avrcpVolumePct    = 100;
    bool isPlaying        = false;
    std::wstring codecInfo;
    std::wstring peerAddr;
    std::wstring nowPlaying;
};

class BtReceiver {
public:
    using LogCallback = std::function<void(const std::wstring&)>;
    using VolumeCallback = std::function<bool(int vol0to127)>; // return true if applied to hardware endpoint

    static constexpr size_t kRingCapacity = 16384; // power of 2 (~341 ms @ 48 kHz)
    static constexpr size_t kRingMask     = kRingCapacity - 1;

    BtReceiver();
    ~BtReceiver();

    BtReceiver(const BtReceiver&) = delete;
    BtReceiver& operator=(const BtReceiver&) = delete;

    bool Start(const std::wstring& exeDir, double outSampleRate,
               double targetBufferMs, double trimDb, bool autoConnect,
               LogCallback logCb = nullptr, VolumeCallback volCb = nullptr);
    void Stop();

    bool IsRunning() const { return m_running.load(std::memory_order_acquire); }

    void SetTargetBufferMs(double ms);
    void SetTrimDb(double db);

    // Send AVRCP / connection command to helper ("TOGGLE", "PLAY", "PAUSE", "NEXT", "PREV", "CONNECT", "DISCONNECT")
    void SendCommand(const char* cmd);

    // Called from WASAPI render thread: pulls one stereo 64-bit frame (already trimmed)
    void PullFrame(double& outL, double& outR);

    // Called from UI thread (~1 Hz)
    BtTelemetry GetTelemetry() const;

private:
    void PipeRecvLoop();
    void StdoutReadLoop();
    void HandleStatusLine(const std::string& line);
    void PushFloatFrames(const float* lr, uint32_t frames);
    bool PopRingFrame(double& l, double& r);
    void UpdatePiController(size_t currentFillFrames, double inSr);

    static inline double Hermite4(double y0, double y1, double y2, double y3, double t) {
        double c0 = y1;
        double c1 = 0.5 * (y2 - y0);
        double c2 = y0 - 2.5 * y1 + 2.0 * y2 - 0.5 * y3;
        double c3 = 0.5 * (y3 - y0) + 1.5 * (y1 - y2);
        return ((c3 * t + c2) * t + c1) * t + c0;
    }

    std::atomic<bool> m_running{ false };
    std::atomic<bool> m_stopRequested{ false };
    double m_outSampleRate = 48000.0;
    LogCallback m_logCb;
    VolumeCallback m_volCb;

    // Opaque Win32 handles (void* avoids leaking windows.h)
    void* m_hStopEvent  = nullptr;
    void* m_hAudioPipe  = nullptr;
    void* m_hStdoutRead = nullptr;
    void* m_hStdinWrite = nullptr;
    void* m_hChildProc  = nullptr;
    void* m_hJob        = nullptr;

    std::mutex m_stdinMutex;
    std::thread m_pipeThread;
    std::thread m_stdoutThread;

    // Live-tunable parameters
    std::atomic<double>   m_targetBufferMs{ 25.0 };
    std::atomic<double>   m_trimGain{ 1.0 };
    std::atomic<double>   m_avrcpTargetGain{ 1.0 };
    std::atomic<int>      m_avrcpVolPct{ 100 };
    std::atomic<bool>     m_isPlaying{ false };
    std::atomic<uint32_t> m_inSampleRate{ 48000 };
    std::atomic<bool>     m_resetRequested{ false };

    // Lock-free SPSC ring buffer (heap-allocated)
    std::vector<double> m_ringL;
    std::vector<double> m_ringR;
    alignas(64) std::atomic<uint64_t> m_writePos{ 0 };
    alignas(64) std::atomic<uint64_t> m_readPos{ 0 };

    // Consumer-only resampler & PLC state
    bool m_buffering = true;
    bool m_plcActive = false;
    uint32_t m_plcFrames = 0;
    double m_plcDecay = 1.0;
    double m_histL[4] = {};
    double m_histR[4] = {};
    double m_frac = 0.0;
    double m_avgFill = 0.0;
    double m_piIntegrator = 0.0;
    double m_driftPpm = 0.0;
    double m_avrcpSmoothGain = 1.0;
    uint32_t m_piSampleCounter = 0;

    // Telemetry
    std::atomic<int>      m_state{ static_cast<int>(BtTelemetry::State::Stopped) };
    std::atomic<bool>     m_streamActive{ false };
    std::atomic<double>   m_telemDriftPpm{ 0.0 };
    std::atomic<uint64_t> m_underruns{ 0 };
    std::atomic<uint64_t> m_overruns{ 0 };

    mutable std::mutex m_telemMutex;
    std::wstring m_codecInfo;
    std::wstring m_peerAddr;
    std::wstring m_nowPlaying;
};
