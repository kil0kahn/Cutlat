#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <avrt.h>

#include "udp_receiver.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <sstream>
#include <utility>
#include <vector>

#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "avrt.lib")
#endif

static inline uint16_t ReadLe16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

static inline uint32_t ReadLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

UdpReceiver::UdpReceiver()
    : m_ringL(kRingCapacity, 0.0),
      m_ringR(kRingCapacity, 0.0),
      m_reorder(kReorderSlots) {}

UdpReceiver::~UdpReceiver() {
    Stop();
}

void UdpReceiver::SetTargetBufferMs(double ms) {
    double clamped = std::clamp(ms, 15.0, 80.0);
    m_targetBufferMs.store(clamped, std::memory_order_relaxed);
}

void UdpReceiver::SetTrimDb(double db) {
    double clamped = std::clamp(db, -60.0, 12.0);
    double gain = std::pow(10.0, clamped / 20.0);
    m_trimGain.store(gain, std::memory_order_relaxed);
}

bool UdpReceiver::Start(int udpPort, double outSampleRate, double targetBufferMs,
                        double trimDb, LogCallback logCb) {
    Stop();

    m_port = std::clamp(udpPort, 1024, 65535);
    m_outSampleRate = (outSampleRate > 0.0) ? outSampleRate : 48000.0;
    m_nominalStep = static_cast<double>(kSourceSampleRate) / m_outSampleRate;
    m_logCb = std::move(logCb);

    SetTargetBufferMs(targetBufferMs);
    SetTrimDb(trimDb);

    // Reset ring, reorder, resampler, and telemetry state
    m_writePos.store(0, std::memory_order_relaxed);
    m_readPos.store(0, std::memory_order_relaxed);
    FlushReorder();

    m_buffering = true;
    m_plcActive = false;
    m_plcFrames = 0;
    m_plcDecay = 1.0;
    std::memset(m_histL, 0, sizeof(m_histL));
    std::memset(m_histR, 0, sizeof(m_histR));
    m_frac = 0.0;
    m_avgFill = m_targetBufferMs.load(std::memory_order_relaxed) * (static_cast<double>(kSourceSampleRate) / 1000.0);
    m_piIntegrator = 0.0;
    m_driftPpm = 0.0;
    m_piSampleCounter = 0;

    m_streamActive.store(false, std::memory_order_relaxed);
    m_streamSilent.store(false, std::memory_order_relaxed);
    m_telemDriftPpm.store(0.0, std::memory_order_relaxed);
    m_packetsRecv.store(0, std::memory_order_relaxed);
    m_lostPackets.store(0, std::memory_order_relaxed);
    m_latePackets.store(0, std::memory_order_relaxed);
    m_underruns.store(0, std::memory_order_relaxed);
    m_overruns.store(0, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(m_telemMutex);
        std::memset(m_gapSamples, 0, sizeof(m_gapSamples));
        m_gapWriteIdx = 0;
        m_gapCount = 0;
        m_senderIp.clear();
    }

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        if (m_logCb) m_logCb(L"[Wi-Fi UDP] WSAStartup failed.");
        return false;
    }
    m_wsaStarted = true;

    SOCKET sock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET) {
        if (m_logCb) m_logCb(L"[Wi-Fi UDP] Failed to create UDP socket.");
        WSACleanup();
        m_wsaStarted = false;
        return false;
    }

    int reuse = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));

    int rcvBuf = 256 * 1024;
    setsockopt(sock, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcvBuf), sizeof(rcvBuf));

    DWORD rcvTimeoutMs = 100;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rcvTimeoutMs), sizeof(rcvTimeoutMs));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(static_cast<u_short>(m_port));

    if (::bind(sock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        int err = WSAGetLastError();
        if (m_logCb) {
            std::wostringstream oss;
            oss << L"[Wi-Fi UDP] Failed to bind UDP port " << m_port << L" (WSA error " << err << L").";
            m_logCb(oss.str());
        }
        closesocket(sock);
        WSACleanup();
        m_wsaStarted = false;
        return false;
    }

    m_socket.store(static_cast<uintptr_t>(sock), std::memory_order_release);
    m_stopRequested.store(false, std::memory_order_release);
    m_state.store(static_cast<int>(UdpTelemetry::State::Listening), std::memory_order_relaxed);
    m_running.store(true, std::memory_order_release);

    if (m_logCb) {
        std::wostringstream oss;
        oss << L"[Wi-Fi UDP] Listening on UDP :" << m_port
            << L" | Target Buffer: " << std::fixed << std::setprecision(1)
            << m_targetBufferMs.load(std::memory_order_relaxed)
            << L" ms | Trim: " << std::setprecision(1) << trimDb << L" dB";
        m_logCb(oss.str());
    }

    m_recvThread = std::thread(&UdpReceiver::RecvLoop, this);
    return true;
}

void UdpReceiver::Stop() {
    m_stopRequested.store(true, std::memory_order_release);

    SOCKET sock = static_cast<SOCKET>(m_socket.exchange(static_cast<uintptr_t>(INVALID_SOCKET), std::memory_order_acq_rel));
    if (sock != INVALID_SOCKET) {
        closesocket(sock);
    }

    if (m_recvThread.joinable()) {
        m_recvThread.join();
    }

    if (m_wsaStarted) {
        WSACleanup();
        m_wsaStarted = false;
    }

    m_running.store(false, std::memory_order_release);
    m_streamActive.store(false, std::memory_order_relaxed);
    m_streamSilent.store(false, std::memory_order_relaxed);
    m_state.store(static_cast<int>(UdpTelemetry::State::Stopped), std::memory_order_relaxed);
}

void UdpReceiver::FlushReorder() {
    for (auto& slot : m_reorder) {
        slot.valid = false;
    }
    m_haveSeq = false;
    m_expectedSeq = 0;
}

void UdpReceiver::PushSamplesToRing(const int16_t* pcm, uint32_t frames, bool isSilence) {
    if (frames == 0) return;

    uint64_t w = m_writePos.load(std::memory_order_relaxed);
    uint64_t r = m_readPos.load(std::memory_order_acquire);
    uint64_t used = w - r;

    if (used + frames >= kRingCapacity) {
        m_overruns.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    constexpr double kInv32768 = 1.0 / 32768.0;
    if (isSilence || pcm == nullptr) {
        for (uint32_t i = 0; i < frames; ++i) {
            size_t idx = static_cast<size_t>((w + i) & kRingMask);
            m_ringL[idx] = 0.0;
            m_ringR[idx] = 0.0;
        }
    } else {
        for (uint32_t i = 0; i < frames; ++i) {
            size_t idx = static_cast<size_t>((w + i) & kRingMask);
            m_ringL[idx] = static_cast<double>(pcm[i * 2]) * kInv32768;
            m_ringR[idx] = static_cast<double>(pcm[i * 2 + 1]) * kInv32768;
        }
    }

    m_writePos.store(w + frames, std::memory_order_release);
}

void UdpReceiver::DrainReorderReady() {
    while (true) {
        ReorderSlot& slot = m_reorder[m_expectedSeq & kReorderMask];
        if (!slot.valid || slot.seq != m_expectedSeq) break;

        bool isSilent = (slot.flags & kFlagSilence) != 0;
        PushSamplesToRing(slot.pcm, slot.frames, isSilent);
        slot.valid = false;
        m_expectedSeq = static_cast<uint16_t>(m_expectedSeq + 1);
    }
}

void UdpReceiver::RecordArrivalGapMs(double gapMs) {
    std::lock_guard<std::mutex> lk(m_telemMutex);
    m_gapSamples[m_gapWriteIdx] = gapMs;
    m_gapWriteIdx = (m_gapWriteIdx + 1) % kGapWindow;
    if (m_gapCount < kGapWindow) ++m_gapCount;
}

void UdpReceiver::RecvLoop() {
    DWORD taskIndex = 0;
    HANDLE hMmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);

    LARGE_INTEGER qpcFreq{};
    QueryPerformanceFrequency(&qpcFreq);
    const double qpcToMs = (qpcFreq.QuadPart > 0) ? (1000.0 / static_cast<double>(qpcFreq.QuadPart)) : 0.0;

    LARGE_INTEGER lastPktTime{};
    bool hasLastPkt = false;

    uint8_t buf[4096];

    while (!m_stopRequested.load(std::memory_order_acquire)) {
        SOCKET sock = static_cast<SOCKET>(m_socket.load(std::memory_order_acquire));
        if (sock == INVALID_SOCKET) break;

        sockaddr_in from{};
        int fromLen = sizeof(from);
        int n = ::recvfrom(sock, reinterpret_cast<char*>(buf), sizeof(buf), 0,
                           reinterpret_cast<sockaddr*>(&from), &fromLen);

        if (n == SOCKET_ERROR) {
            int err = WSAGetLastError();
            if (err == WSAETIMEDOUT) {
                if (hasLastPkt) {
                    LARGE_INTEGER now{};
                    QueryPerformanceCounter(&now);
                    double idleMs = static_cast<double>(now.QuadPart - lastPktTime.QuadPart) * qpcToMs;
                    if (idleMs > 300.0) {
                        m_streamActive.store(false, std::memory_order_relaxed);
                        m_streamSilent.store(false, std::memory_order_relaxed);
                        m_state.store(static_cast<int>(UdpTelemetry::State::Listening), std::memory_order_relaxed);
                        FlushReorder();
                        hasLastPkt = false;
                    }
                }
                continue;
            }
            if (m_stopRequested.load(std::memory_order_acquire)) break;
            continue;
        }

        if (n < static_cast<int>(kHeaderBytes)) continue;
        if (buf[0] != 'C' || buf[1] != 'T' || buf[2] != 'L' || buf[3] != 'T') continue;

        uint16_t seq = ReadLe16(buf + 4);
        uint16_t flags = ReadLe16(buf + 6);
        (void)ReadLe32(buf + 8); // samplePos (reserved for future diagnostics)

        if (flags & kFlagStopped) {
            m_streamActive.store(false, std::memory_order_relaxed);
            m_streamSilent.store(false, std::memory_order_relaxed);
            m_state.store(static_cast<int>(UdpTelemetry::State::Listening), std::memory_order_relaxed);
            FlushReorder();
            hasLastPkt = false;
            continue;
        }

        // Track sender IP string on first packet or change
        wchar_t ipBuf[64] = {};
        if (InetNtopW(AF_INET, &from.sin_addr, ipBuf, 64)) {
            std::lock_guard<std::mutex> lk(m_telemMutex);
            if (m_senderIp != ipBuf) m_senderIp = ipBuf;
        }

        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        if (hasLastPkt) {
            double gapMs = static_cast<double>(now.QuadPart - lastPktTime.QuadPart) * qpcToMs;
            if (gapMs >= 0.0 && gapMs < 5000.0) {
                RecordArrivalGapMs(gapMs);
            }
        }
        lastPktTime = now;
        hasLastPkt = true;

        m_packetsRecv.fetch_add(1, std::memory_order_relaxed);
        m_streamActive.store(true, std::memory_order_relaxed);

        bool isSilence = (flags & kFlagSilence) != 0;
        m_streamSilent.store(isSilence, std::memory_order_relaxed);

        size_t payloadBytes = static_cast<size_t>(n) - kHeaderBytes;
        uint32_t frames = static_cast<uint32_t>(payloadBytes / 4); // 2 ch * 2 bytes
        if (frames == 0 && isSilence) {
            frames = static_cast<uint32_t>(kNominalFrames);
        }
        if (frames == 0 || frames > kMaxPacketFrames) continue;

        const int16_t* pcmPtr = (payloadBytes >= static_cast<size_t>(frames) * 4)
            ? reinterpret_cast<const int16_t*>(buf + kHeaderBytes)
            : nullptr;

        if (!m_haveSeq) {
            m_haveSeq = true;
            m_expectedSeq = static_cast<uint16_t>(seq + 1);
            PushSamplesToRing(pcmPtr, frames, isSilence);
            continue;
        }

        int16_t diff = static_cast<int16_t>(seq - m_expectedSeq);
        if (diff > 64 || diff < -64) {
            // Stream restart or large jump
            FlushReorder();
            m_haveSeq = true;
            m_expectedSeq = static_cast<uint16_t>(seq + 1);
            PushSamplesToRing(pcmPtr, frames, isSilence);
            continue;
        }

        if (diff < 0) {
            m_latePackets.fetch_add(1, std::memory_order_relaxed);
            continue;
        }

        if (diff == 0) {
            PushSamplesToRing(pcmPtr, frames, isSilence);
            m_expectedSeq = static_cast<uint16_t>(m_expectedSeq + 1);
            DrainReorderReady();
            continue;
        }

        // diff > 0: future packet; advance past stale missing packets if gap >= 4 (20 ms)
        if (diff >= static_cast<int16_t>(kReorderSlots)) {
            int16_t advance = diff - static_cast<int16_t>(kReorderSlots - 1);
            for (int16_t i = 0; i < advance; ++i) {
                ReorderSlot& s = m_reorder[m_expectedSeq & kReorderMask];
                if (s.valid && s.seq == m_expectedSeq) {
                    PushSamplesToRing(s.pcm, s.frames, (s.flags & kFlagSilence) != 0);
                    s.valid = false;
                } else {
                    m_lostPackets.fetch_add(1, std::memory_order_relaxed);
                }
                m_expectedSeq = static_cast<uint16_t>(m_expectedSeq + 1);
            }
            DrainReorderReady();
            diff = static_cast<int16_t>(seq - m_expectedSeq);
        }

        // Store in reorder slot
        ReorderSlot& dst = m_reorder[seq & kReorderMask];
        dst.valid = true;
        dst.seq = seq;
        dst.flags = flags;
        dst.frames = frames;
        if (pcmPtr && !isSilence) {
            std::memcpy(dst.pcm, pcmPtr, static_cast<size_t>(frames) * 4);
        } else {
            std::memset(dst.pcm, 0, static_cast<size_t>(frames) * 4);
        }

        // If we're 4+ packets ahead (~20 ms), skip the oldest missing packet so we don't stall playback
        if (diff >= 4) {
            while (static_cast<int16_t>(seq - m_expectedSeq) >= 4) {
                ReorderSlot& s = m_reorder[m_expectedSeq & kReorderMask];
                if (s.valid && s.seq == m_expectedSeq) {
                    PushSamplesToRing(s.pcm, s.frames, (s.flags & kFlagSilence) != 0);
                    s.valid = false;
                } else {
                    m_lostPackets.fetch_add(1, std::memory_order_relaxed);
                }
                m_expectedSeq = static_cast<uint16_t>(m_expectedSeq + 1);
            }
            DrainReorderReady();
        }
    }

    if (hMmcss) AvRevertMmThreadCharacteristics(hMmcss);
}

bool UdpReceiver::PopRingFrame(double& l, double& r) {
    uint64_t rPos = m_readPos.load(std::memory_order_relaxed);
    uint64_t wPos = m_writePos.load(std::memory_order_acquire);
    if (rPos >= wPos) return false;

    size_t idx = static_cast<size_t>(rPos & kRingMask);
    l = m_ringL[idx];
    r = m_ringR[idx];
    m_readPos.store(rPos + 1, std::memory_order_release);
    return true;
}

void UdpReceiver::UpdatePiController(size_t currentFillFrames) {
    double targetFrames = m_targetBufferMs.load(std::memory_order_relaxed) *
                          (static_cast<double>(kSourceSampleRate) / 1000.0);

    // Smooth fill estimate (~0.5 s time constant at 10 ms update rate)
    m_avgFill += 0.02 * (static_cast<double>(currentFillFrames) - m_avgFill);
    double err = m_avgFill - targetFrames;

    // Gentle PI loop: positive err (buffer too full) -> speed up consumption (+ppm)
    constexpr double kKp = 0.25;
    constexpr double kKi = 0.004;
    m_piIntegrator = std::clamp(m_piIntegrator + kKi * err, -2000.0, 2000.0);
    m_driftPpm = std::clamp(kKp * err + m_piIntegrator, -2500.0, 2500.0);
    m_telemDriftPpm.store(m_driftPpm, std::memory_order_relaxed);
}

void UdpReceiver::PullFrame(double& outL, double& outR) {
    uint64_t rPos = m_readPos.load(std::memory_order_relaxed);
    uint64_t wPos = m_writePos.load(std::memory_order_acquire);
    uint64_t avail = (wPos >= rPos) ? (wPos - rPos) : 0;

    double targetMs = m_targetBufferMs.load(std::memory_order_relaxed);
    uint64_t targetFrames = static_cast<uint64_t>(targetMs * (static_cast<double>(kSourceSampleRate) / 1000.0));
    if (targetFrames < 480) targetFrames = 480;

    // Consumer-side overrun guard: if latency grew > target + 50 ms, trim excess
    uint64_t maxAllowed = targetFrames + 2400;
    if (avail > maxAllowed) {
        uint64_t drop = avail - (targetFrames + 240);
        m_readPos.store(rPos + drop, std::memory_order_release);
        rPos += drop;
        avail = wPos - rPos;
        m_overruns.fetch_add(1, std::memory_order_relaxed);
    }

    if (m_buffering) {
        if (avail < targetFrames + 4) {
            // Smoothly decay any leftover PLC tail while waiting for buffer fill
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
                m_state.store(static_cast<int>(UdpTelemetry::State::Buffering), std::memory_order_relaxed);
            }
            return;
        }

        // Prime 4-sample Hermite history window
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

    // Update PI drift controller every ~10 ms (480 output frames @ 48 kHz)
    if (++m_piSampleCounter >= 480) {
        m_piSampleCounter = 0;
        UpdatePiController(static_cast<size_t>(avail));
    }

    double step = m_nominalStep * (1.0 + m_driftPpm * 1e-6);
    m_frac += step;

    while (m_frac >= 1.0) {
        m_frac -= 1.0;

        double nextL = 0.0, nextR = 0.0;
        if (PopRingFrame(nextL, nextR)) {
            m_plcActive = false;
            m_plcFrames = 0;
            m_plcDecay = 1.0;
        } else {
            // Brief underrun: exponential-decay PLC (no hard zero click)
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

            // If underrun lasts > 10 ms (480 frames), re-enter buffering to cleanly refill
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

    // Update live state
    if (!m_streamActive.load(std::memory_order_relaxed)) {
        m_state.store(static_cast<int>(UdpTelemetry::State::Listening), std::memory_order_relaxed);
    } else if (m_streamSilent.load(std::memory_order_relaxed)) {
        m_state.store(static_cast<int>(UdpTelemetry::State::Silent), std::memory_order_relaxed);
    } else {
        m_state.store(static_cast<int>(UdpTelemetry::State::Streaming), std::memory_order_relaxed);
    }

    double l = Hermite4(m_histL[0], m_histL[1], m_histL[2], m_histL[3], m_frac);
    double r = Hermite4(m_histR[0], m_histR[1], m_histR[2], m_histR[3], m_frac);

    double trim = m_trimGain.load(std::memory_order_relaxed);
    outL = std::clamp(l * trim, -1.0, 1.0);
    outR = std::clamp(r * trim, -1.0, 1.0);
}

UdpTelemetry UdpReceiver::GetTelemetry() const {
    UdpTelemetry t;
    t.state          = static_cast<UdpTelemetry::State>(m_state.load(std::memory_order_relaxed));
    t.bufferTargetMs = m_targetBufferMs.load(std::memory_order_relaxed);
    t.driftPpm       = m_telemDriftPpm.load(std::memory_order_relaxed);
    t.packetsRecv    = m_packetsRecv.load(std::memory_order_relaxed);
    t.lostPackets    = m_lostPackets.load(std::memory_order_relaxed);
    t.latePackets    = m_latePackets.load(std::memory_order_relaxed);
    t.underruns      = m_underruns.load(std::memory_order_relaxed);
    t.overruns       = m_overruns.load(std::memory_order_relaxed);

    uint64_t w = m_writePos.load(std::memory_order_acquire);
    uint64_t r = m_readPos.load(std::memory_order_acquire);
    uint64_t fill = (w >= r) ? (w - r) : 0;
    t.bufferCurMs = static_cast<double>(fill) * 1000.0 / static_cast<double>(kSourceSampleRate);

    std::vector<double> gaps;
    {
        std::lock_guard<std::mutex> lk(m_telemMutex);
        t.senderIp = m_senderIp;
        gaps.assign(m_gapSamples, m_gapSamples + m_gapCount);
    }

    if (!gaps.empty()) {
        double sum = 0.0;
        double maxV = 0.0;
        for (double v : gaps) {
            sum += v;
            if (v > maxV) maxV = v;
        }
        std::sort(gaps.begin(), gaps.end());
        size_t p99Idx = (gaps.size() * 99) / 100;
        if (p99Idx >= gaps.size()) p99Idx = gaps.size() - 1;
        t.arrivalAvgMs = sum / static_cast<double>(gaps.size());
        t.arrivalP99Ms = gaps[p99Idx];
        t.arrivalMaxMs = maxV;
    }

    return t;
}
