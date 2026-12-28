#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// Cutlat Push-UDP Audio Receiver ("CTLT" wire protocol)
// - Passive UDP listener (default port 9090, 48 kHz stereo 16-bit LE PCM)
// - 16-slot packet reorder window + lock-free SPSC ring buffer (16384 stereo frames)
// - 4-point Hermite cubic resampler with gentle PI clock-drift lock (+/- 2500 ppm)
// - Smooth exponential-decay PLC on brief underruns
// - 64-bit double Wi-Fi input trim applied prior to 2.1 DSP
// - Thread-safe telemetry snapshot for ~1 Hz UI refresh

struct UdpTelemetry {
    enum class State {
        Stopped,
        Listening,
        Buffering,
        Streaming,
        Silent
    };

    State state            = State::Stopped;
    double arrivalAvgMs    = 0.0;
    double arrivalP99Ms    = 0.0;
    double arrivalMaxMs    = 0.0;
    double bufferCurMs     = 0.0;
    double bufferTargetMs  = 30.0;
    double driftPpm        = 0.0;
    uint64_t packetsRecv   = 0;
    uint64_t lostPackets   = 0;
    uint64_t latePackets   = 0;
    uint64_t underruns     = 0;
    uint64_t overruns      = 0;
    std::wstring senderIp;
};

class UdpReceiver {
public:
    using LogCallback = std::function<void(const std::wstring&)>;

    static constexpr uint32_t kSourceSampleRate = 48000;
    static constexpr size_t   kHeaderBytes      = 12;
    static constexpr size_t   kNominalFrames    = 240;  // 5.0 ms @ 48 kHz
    static constexpr size_t   kMaxPacketFrames  = 960;  // up to 20 ms per datagram
    static constexpr size_t   kRingCapacity     = 16384; // power of 2 (~341 ms @ 48 kHz)
    static constexpr size_t   kRingMask         = kRingCapacity - 1;
    static constexpr size_t   kReorderSlots     = 16;
    static constexpr size_t   kReorderMask      = kReorderSlots - 1;

    static constexpr uint16_t kFlagSilence      = 0x0001;
    static constexpr uint16_t kFlagStopped      = 0x0002;

    UdpReceiver();
    ~UdpReceiver();

    UdpReceiver(const UdpReceiver&) = delete;
    UdpReceiver& operator=(const UdpReceiver&) = delete;

    bool Start(int udpPort, double outSampleRate, double targetBufferMs,
               double trimDb, LogCallback logCb = nullptr);
    void Stop();

    bool IsRunning() const { return m_running.load(std::memory_order_acquire); }

    // Live-adjustable parameters (safe to call from UI thread while streaming)
    void SetTargetBufferMs(double ms);
    void SetTrimDb(double db);

    // Called from WASAPI render thread: pulls one stereo 64-bit frame (already trimmed)
    void PullFrame(double& outL, double& outR);

    // Called from UI thread (~1 Hz)
    UdpTelemetry GetTelemetry() const;

private:
    struct ReorderSlot {
        bool valid = false;
        uint16_t seq = 0;
        uint16_t flags = 0;
        uint32_t frames = 0;
        int16_t pcm[kMaxPacketFrames * 2] = {};
    };

    void RecvLoop();
    void PushSamplesToRing(const int16_t* pcm, uint32_t frames, bool isSilence);
    void DrainReorderReady();
    void FlushReorder();
    bool PopRingFrame(double& l, double& r);
    void UpdatePiController(size_t currentFillFrames);
    void RecordArrivalGapMs(double gapMs);

    static inline double Hermite4(double y0, double y1, double y2, double y3, double t) {
        double c0 = y1;
        double c1 = 0.5 * (y2 - y0);
        double c2 = y0 - 2.5 * y1 + 2.0 * y2 - 0.5 * y3;
        double c3 = 0.5 * (y3 - y0) + 1.5 * (y1 - y2);
        return ((c3 * t + c2) * t + c1) * t + c0;
    }

    // Lifecycle & socket (opaque uintptr_t avoids leaking winsock2.h into callers)
    std::atomic<bool> m_running{ false };
    std::atomic<bool> m_stopRequested{ false };
    std::atomic<uintptr_t> m_socket{ static_cast<uintptr_t>(~0ULL) };
    bool m_wsaStarted = false;
    int m_port = 9090;
    double m_outSampleRate = 48000.0;
    double m_nominalStep = 1.0;
    LogCallback m_logCb;
    std::thread m_recvThread;

    // Live-tunable parameters
    std::atomic<double> m_targetBufferMs{ 30.0 };
    std::atomic<double> m_trimGain{ 0.19952623149688797 }; // -14.0 dB

    // Lock-free SPSC ring buffer (heap-allocated in constructor; producer: RecvLoop, consumer: PullFrame)
    std::vector<double> m_ringL;
    std::vector<double> m_ringR;
    alignas(64) std::atomic<uint64_t> m_writePos{ 0 };
    alignas(64) std::atomic<uint64_t> m_readPos{ 0 };

    // Producer-only reorder state (heap-allocated in constructor)
    std::vector<ReorderSlot> m_reorder;
    bool m_haveSeq = false;
    uint16_t m_expectedSeq = 0;

    // Consumer-only resampler, buffering & PLC state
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
    uint32_t m_piSampleCounter = 0;

    // Telemetry state
    std::atomic<int> m_state{ static_cast<int>(UdpTelemetry::State::Stopped) };
    std::atomic<bool> m_streamActive{ false };
    std::atomic<bool> m_streamSilent{ false };
    std::atomic<double> m_telemDriftPpm{ 0.0 };
    std::atomic<uint64_t> m_packetsRecv{ 0 };
    std::atomic<uint64_t> m_lostPackets{ 0 };
    std::atomic<uint64_t> m_latePackets{ 0 };
    std::atomic<uint64_t> m_underruns{ 0 };
    std::atomic<uint64_t> m_overruns{ 0 };

    mutable std::mutex m_telemMutex;
    static constexpr size_t kGapWindow = 256;
    double m_gapSamples[kGapWindow] = {};
    size_t m_gapWriteIdx = 0;
    size_t m_gapCount = 0;
    std::wstring m_senderIp;
};
