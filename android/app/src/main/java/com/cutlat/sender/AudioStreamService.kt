package com.cutlat.sender

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.graphics.drawable.Icon
import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioPlaybackCaptureConfiguration
import android.media.AudioRecord
import android.media.projection.MediaProjection
import android.media.projection.MediaProjectionManager
import android.net.wifi.WifiManager
import android.os.Build
import android.os.IBinder
import android.os.PowerManager
import android.os.Process
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetAddress
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference

class AudioStreamService : Service() {

    companion object {
        const val ACTION_START = "com.cutlat.sender.ACTION_START"
        const val ACTION_STOP = "com.cutlat.sender.ACTION_STOP"
        const val ACTION_VOL_DOWN = "com.cutlat.sender.ACTION_VOL_DOWN"
        const val ACTION_VOL_UP = "com.cutlat.sender.ACTION_VOL_UP"
        const val EXTRA_RESULT_CODE = "result_code"
        const val EXTRA_RESULT_DATA = "result_data"
        const val EXTRA_TARGET_IP = "target_ip"
        const val EXTRA_TARGET_PORT = "target_port"
        const val EXTRA_PACKET_FRAMES = "packet_frames"
        const val EXTRA_IDLE_AUTO_STOP = "idle_auto_stop"

        private const val PREFS_NAME = "cutlat_sender_prefs"
        private const val KEY_MANUAL_VOL = "manual_vol_pct"
        private const val VOL_STEP = 5

        private const val CHANNEL_ID = "cutlat_audio_stream"
        private const val NOTIF_ID = 1001

        private const val SAMPLE_RATE = 48000
        private const val DEFAULT_PACKET_FRAMES = 360 // 7.5 ms @ 48 kHz (1452 B, single 1500 MTU)
        private const val HEADER_BYTES = 12

        private const val FLAG_SILENCE = 0x0001
        private const val FLAG_STOPPED = 0x0002

        private const val SILENCE_ENTER_MS = 250L      // Drop to keepalive after 250 ms silence
        private const val KEEPALIVE_INTERVAL_MS = 1000L // 12 B keepalive every 1 s during silence
        private const val WIFI_SLEEP_IDLE_MS = 5000L   // Release Wi-Fi locks after 5 s silence
        private const val AUTO_STOP_IDLE_MS = 30L * 60L * 1000L // 30 min idle auto-stop

        val isStreaming = AtomicBoolean(false)
        val isIdleSleep = AtomicBoolean(false)
        val packetsPerSec = AtomicInteger(0)
        val statusText = AtomicReference("Stopped")
        val streamVolumePercent = AtomicInteger(80)
        val activePacketFrames = AtomicInteger(DEFAULT_PACKET_FRAMES)
    }

    private var currentIp: String = "192.168.1.105"
    private var currentPort: Int = 9090
    private var currentPacketFrames: Int = DEFAULT_PACKET_FRAMES
    private var idleAutoStopEnabled: Boolean = true

    private var mediaProjection: MediaProjection? = null
    private var audioRecord: AudioRecord? = null
    private var streamThread: Thread? = null
    private val running = AtomicBoolean(false)

    private var wakeLock: PowerManager.WakeLock? = null
    private var wifiLockHighPerf: WifiManager.WifiLock? = null
    private var wifiLockLowLatency: WifiManager.WifiLock? = null
    private val wifiLocksHeld = AtomicBoolean(false)

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        when (intent?.action) {
            ACTION_STOP -> {
                stopStreaming()
                stopSelf()
                return START_NOT_STICKY
            }
            ACTION_VOL_DOWN -> {
                adjustManualVolume(-VOL_STEP)
                return START_STICKY
            }
            ACTION_VOL_UP -> {
                adjustManualVolume(VOL_STEP)
                return START_STICKY
            }
            ACTION_START -> {
                val resultCode = intent.getIntExtra(EXTRA_RESULT_CODE, 0)
                val resultData: Intent? = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                    intent.getParcelableExtra(EXTRA_RESULT_DATA, Intent::class.java)
                } else {
                    @Suppress("DEPRECATION")
                    intent.getParcelableExtra(EXTRA_RESULT_DATA)
                }
                val targetIp = intent.getStringExtra(EXTRA_TARGET_IP) ?: "192.168.1.105"
                val targetPort = intent.getIntExtra(EXTRA_TARGET_PORT, 9090)
                val pktFrames = intent.getIntExtra(EXTRA_PACKET_FRAMES, DEFAULT_PACKET_FRAMES).coerceIn(120, 480)
                val autoStop = intent.getBooleanExtra(EXTRA_IDLE_AUTO_STOP, true)

                if (resultData == null) {
                    statusText.set("Error: Missing MediaProjection consent")
                    stopSelf()
                    return START_NOT_STICKY
                }

                currentIp = targetIp
                currentPort = targetPort
                currentPacketFrames = pktFrames
                idleAutoStopEnabled = autoStop
                activePacketFrames.set(pktFrames)

                startForegroundWithNotification(targetIp, targetPort)
                startStreaming(resultCode, resultData, targetIp, targetPort, pktFrames)
                return START_STICKY
            }
        }
        return START_NOT_STICKY
    }

    override fun onDestroy() {
        stopStreaming()
        super.onDestroy()
    }

    private fun adjustManualVolume(delta: Int) {
        val next = (streamVolumePercent.get() + delta).coerceIn(0, 100)
        streamVolumePercent.set(next)
        getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
            .edit()
            .putInt(KEY_MANUAL_VOL, next)
            .apply()
        val nm = getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
        nm.notify(NOTIF_ID, buildNotification(currentIp, currentPort))
    }

    private fun buildNotification(ip: String, port: Int): Notification {
        val openIntent = Intent(this, MainActivity::class.java).apply {
            flags = Intent.FLAG_ACTIVITY_SINGLE_TOP or Intent.FLAG_ACTIVITY_CLEAR_TOP
        }
        val openPi = PendingIntent.getActivity(
            this, 0, openIntent,
            PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE
        )

        val volDownPi = PendingIntent.getService(
            this, 2,
            Intent(this, AudioStreamService::class.java).apply { action = ACTION_VOL_DOWN },
            PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE
        )
        val volUpPi = PendingIntent.getService(
            this, 3,
            Intent(this, AudioStreamService::class.java).apply { action = ACTION_VOL_UP },
            PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE
        )
        val stopPi = PendingIntent.getService(
            this, 1,
            Intent(this, AudioStreamService::class.java).apply { action = ACTION_STOP },
            PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE
        )

        val volPct = streamVolumePercent.get()
        val msStr = String.format("%.1f", currentPacketFrames / 48.0)

        return Notification.Builder(this, CHANNEL_ID)
            .setContentTitle("Cutlat Wi-Fi Audio • Vol $volPct%")
            .setContentText("48 kHz PCM (${msStr} ms) -> $ip:$port")
            .setSmallIcon(R.drawable.ic_notif_audio)
            .setContentIntent(openPi)
            .setOngoing(true)
            .addAction(Notification.Action.Builder(null as Icon?, "Vol -", volDownPi).build())
            .addAction(Notification.Action.Builder(null as Icon?, "Vol +", volUpPi).build())
            .addAction(Notification.Action.Builder(null as Icon?, "Stop", stopPi).build())
            .build()
    }

    private fun startForegroundWithNotification(ip: String, port: Int) {
        val nm = getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
        val channel = NotificationChannel(
            CHANNEL_ID,
            "Cutlat Audio Stream",
            NotificationManager.IMPORTANCE_LOW
        ).apply {
            description = "Active low-latency Wi-Fi UDP audio streaming"
            setShowBadge(false)
        }
        nm.createNotificationChannel(channel)

        startForeground(
            NOTIF_ID,
            buildNotification(ip, port),
            ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION
        )
    }

    @Suppress("DEPRECATION")
    private fun acquireWakeLock() {
        val pm = getSystemService(Context.POWER_SERVICE) as PowerManager
        wakeLock = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "Cutlat::AudioStreamWakeLock").apply {
            setReferenceCounted(false)
            acquire()
        }

        val wm = applicationContext.getSystemService(Context.WIFI_SERVICE) as WifiManager
        wifiLockHighPerf = wm.createWifiLock(WifiManager.WIFI_MODE_FULL_HIGH_PERF, "Cutlat::WifiHighPerf").apply {
            setReferenceCounted(false)
        }
        wifiLockLowLatency = wm.createWifiLock(WifiManager.WIFI_MODE_FULL_LOW_LATENCY, "Cutlat::WifiLowLatency").apply {
            setReferenceCounted(false)
        }
        setWifiLocksActive(true)
    }

    private fun setWifiLocksActive(active: Boolean) {
        if (active) {
            if (wifiLocksHeld.compareAndSet(false, true)) {
                try { wifiLockHighPerf?.acquire() } catch (_: Throwable) {}
                try { wifiLockLowLatency?.acquire() } catch (_: Throwable) {}
            }
        } else {
            if (wifiLocksHeld.compareAndSet(true, false)) {
                try { wifiLockHighPerf?.let { if (it.isHeld) it.release() } } catch (_: Throwable) {}
                try { wifiLockLowLatency?.let { if (it.isHeld) it.release() } } catch (_: Throwable) {}
            }
        }
    }

    private fun releaseAllLocks() {
        setWifiLocksActive(false)
        try { wakeLock?.let { if (it.isHeld) it.release() } } catch (_: Throwable) {}
        wakeLock = null
        wifiLockHighPerf = null
        wifiLockLowLatency = null
    }

    private fun startStreaming(resultCode: Int, resultData: Intent, targetIp: String, targetPort: Int, pktFrames: Int) {
        stopStreaming()

        val mpm = getSystemService(Context.MEDIA_PROJECTION_SERVICE) as MediaProjectionManager
        val projection = mpm.getMediaProjection(resultCode, resultData)
        if (projection == null) {
            statusText.set("Error: Failed to obtain MediaProjection")
            stopSelf()
            return
        }
        mediaProjection = projection

        val captureConfig = AudioPlaybackCaptureConfiguration.Builder(projection)
            .addMatchingUsage(AudioAttributes.USAGE_MEDIA)
            .addMatchingUsage(AudioAttributes.USAGE_GAME)
            .addMatchingUsage(AudioAttributes.USAGE_UNKNOWN)
            .build()

        val audioFormat = AudioFormat.Builder()
            .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
            .setSampleRate(SAMPLE_RATE)
            .setChannelMask(AudioFormat.CHANNEL_IN_STEREO)
            .build()

        val payloadBytes = pktFrames * 4
        val minBuf = AudioRecord.getMinBufferSize(
            SAMPLE_RATE,
            AudioFormat.CHANNEL_IN_STEREO,
            AudioFormat.ENCODING_PCM_16BIT
        )
        val bufSize = maxOf(minBuf, payloadBytes * 6)

        val recorder = try {
            AudioRecord.Builder()
                .setAudioFormat(audioFormat)
                .setAudioPlaybackCaptureConfig(captureConfig)
                .setBufferSizeInBytes(bufSize)
                .build()
        } catch (e: Throwable) {
            statusText.set("Error: AudioRecord init failed (${e.message})")
            projection.stop()
            mediaProjection = null
            stopSelf()
            return
        }

        if (recorder.state != AudioRecord.STATE_INITIALIZED) {
            statusText.set("Error: AudioRecord not initialized")
            recorder.release()
            projection.stop()
            mediaProjection = null
            stopSelf()
            return
        }

        audioRecord = recorder
        acquireWakeLock()
        running.set(true)
        isStreaming.set(true)
        isIdleSleep.set(false)
        packetsPerSec.set(0)
        statusText.set("Streaming -> $targetIp:$targetPort")

        streamThread = Thread({
            Process.setThreadPriority(Process.THREAD_PRIORITY_URGENT_AUDIO)
            runCaptureAndSendLoop(recorder, targetIp, targetPort, pktFrames)
        }, "CutlatAudioSender").apply { start() }
    }

    private fun runCaptureAndSendLoop(recorder: AudioRecord, targetIp: String, targetPort: Int, pktFrames: Int) {
        val payloadBytes = pktFrames * 4
        val packetBytes = HEADER_BYTES + payloadBytes
        var socket: DatagramSocket? = null
        try {
            val destAddr = InetAddress.getByName(targetIp)
            socket = DatagramSocket().apply {
                trafficClass = 0xB8 // DSCP EF (46 << 2) / WMM Voice priority
            }

            val packetBuf = ByteArray(packetBytes)
            packetBuf[0] = 'C'.code.toByte()
            packetBuf[1] = 'T'.code.toByte()
            packetBuf[2] = 'L'.code.toByte()
            packetBuf[3] = 'T'.code.toByte()

            val dgram = DatagramPacket(packetBuf, packetBytes, destAddr, targetPort)

            fun computeTargetGain(): Double {
                val pct = streamVolumePercent.get().coerceIn(0, 100)
                if (pct <= 0) return 0.0
                val norm = pct / 100.0
                return norm * norm
            }

            var targetGain = computeTargetGain()
            var currentGain = targetGain
            var volPollCounter = 0

            var seq = 0
            var samplePos = 0L
            var pktCounter = 0
            var lastRateTimeMs = System.currentTimeMillis()
            var silenceStartMs = 0L
            var lastKeepaliveMs = 0L

            recorder.startRecording()

            while (running.get()) {
                var offset = 0
                while (offset < payloadBytes && running.get()) {
                    val read = recorder.read(
                        packetBuf,
                        HEADER_BYTES + offset,
                        payloadBytes - offset,
                        AudioRecord.READ_BLOCKING
                    )
                    if (read <= 0) break
                    offset += read
                }
                if (!running.get() || offset < payloadBytes) break

                // Refresh volume target every ~40 ms
                if (++volPollCounter >= 6) {
                    volPollCounter = 0
                    targetGain = computeTargetGain()
                }

                // Apply click-free volume scaling and detect digital silence
                var allZero = true
                if (currentGain >= 0.9999 && targetGain >= 0.9999) {
                    for (i in HEADER_BYTES until packetBytes) {
                        if (packetBuf[i].toInt() != 0) {
                            allZero = false
                            break
                        }
                    }
                } else {
                    var idx = HEADER_BYTES
                    for (f in 0 until pktFrames) {
                        currentGain += (targetGain - currentGain) * 0.005
                        val g = if (currentGain < 1e-5) 0.0 else currentGain

                        val lRaw = (packetBuf[idx].toInt() and 0xFF) or (packetBuf[idx + 1].toInt() shl 8)
                        val rRaw = (packetBuf[idx + 2].toInt() and 0xFF) or (packetBuf[idx + 3].toInt() shl 8)
                        val lSigned = lRaw.toShort().toInt()
                        val rSigned = rRaw.toShort().toInt()

                        val lOut = (lSigned * g).toInt().coerceIn(-32768, 32767)
                        val rOut = (rSigned * g).toInt().coerceIn(-32768, 32767)

                        if (lOut != 0 || rOut != 0) allZero = false

                        packetBuf[idx] = (lOut and 0xFF).toByte()
                        packetBuf[idx + 1] = ((lOut ushr 8) and 0xFF).toByte()
                        packetBuf[idx + 2] = (rOut and 0xFF).toByte()
                        packetBuf[idx + 3] = ((rOut ushr 8) and 0xFF).toByte()
                        idx += 4
                    }
                }

                val nowMs = System.currentTimeMillis()
                var sendPacket = true
                var sendLen = packetBytes
                var flags = 0

                if (allZero) {
                    flags = FLAG_SILENCE
                    if (silenceStartMs == 0L) silenceStartMs = nowMs
                    val silentDuration = nowMs - silenceStartMs

                    if (idleAutoStopEnabled && silentDuration >= AUTO_STOP_IDLE_MS) {
                        statusText.set("Auto-stopped (30 min idle)")
                        break
                    }

                    if (silentDuration >= WIFI_SLEEP_IDLE_MS && wifiLocksHeld.get()) {
                        setWifiLocksActive(false)
                        isIdleSleep.set(true)
                        statusText.set("Idle (Wi-Fi power save)")
                    }

                    if (silentDuration >= SILENCE_ENTER_MS) {
                        // Silence suppression (DTX): send 12-byte keepalive once per second
                        if (nowMs - lastKeepaliveMs >= KEEPALIVE_INTERVAL_MS) {
                            sendLen = HEADER_BYTES
                            lastKeepaliveMs = nowMs
                        } else {
                            sendPacket = false
                        }
                    }
                } else {
                    if (silenceStartMs != 0L) {
                        silenceStartMs = 0L
                        if (!wifiLocksHeld.get()) {
                            setWifiLocksActive(true)
                        }
                        if (isIdleSleep.getAndSet(false)) {
                            statusText.set("Streaming -> $targetIp:$targetPort")
                        }
                    }
                }

                if (sendPacket) {
                    packetBuf[4] = (seq and 0xFF).toByte()
                    packetBuf[5] = ((seq ushr 8) and 0xFF).toByte()
                    packetBuf[6] = (flags and 0xFF).toByte()
                    packetBuf[7] = ((flags ushr 8) and 0xFF).toByte()
                    packetBuf[8] = (samplePos and 0xFF).toByte()
                    packetBuf[9] = ((samplePos ushr 8) and 0xFF).toByte()
                    packetBuf[10] = ((samplePos ushr 16) and 0xFF).toByte()
                    packetBuf[11] = ((samplePos ushr 24) and 0xFF).toByte()

                    dgram.length = sendLen
                    socket.send(dgram)

                    seq = (seq + 1) and 0xFFFF
                    pktCounter++
                }

                samplePos = (samplePos + pktFrames) and 0xFFFFFFFFL

                val elapsed = nowMs - lastRateTimeMs
                if (elapsed >= 1000L) {
                    val pps = ((pktCounter * 1000L) / elapsed).toInt()
                    packetsPerSec.set(pps)
                    pktCounter = 0
                    lastRateTimeMs = nowMs
                }
            }

            // Send stop signal packets so Windows receiver transitions to Listening immediately
            try {
                packetBuf[4] = (seq and 0xFF).toByte()
                packetBuf[5] = ((seq ushr 8) and 0xFF).toByte()
                packetBuf[6] = (FLAG_STOPPED and 0xFF).toByte()
                packetBuf[7] = ((FLAG_STOPPED ushr 8) and 0xFF).toByte()
                val stopDgram = DatagramPacket(packetBuf, HEADER_BYTES, destAddr, targetPort)
                repeat(3) { socket.send(stopDgram) }
            } catch (_: Throwable) {}
        } catch (e: Throwable) {
            if (running.get()) {
                statusText.set("Error: ${e.message}")
            }
        } finally {
            try { recorder.stop() } catch (_: Throwable) {}
            try { socket?.close() } catch (_: Throwable) {}
            packetsPerSec.set(0)
            isStreaming.set(false)
            isIdleSleep.set(false)
            if (running.getAndSet(false)) {
                if (!statusText.get().startsWith("Auto-stopped")) {
                    statusText.set("Stopped")
                }
                stopSelf()
            }
        }
    }

    private fun stopStreaming() {
        running.set(false)
        isStreaming.set(false)
        isIdleSleep.set(false)
        packetsPerSec.set(0)

        try { audioRecord?.stop() } catch (_: Throwable) {}
        try { streamThread?.join(500) } catch (_: Throwable) {}
        streamThread = null

        try { audioRecord?.release() } catch (_: Throwable) {}
        audioRecord = null

        try { mediaProjection?.stop() } catch (_: Throwable) {}
        mediaProjection = null

        releaseAllLocks()
        statusText.set("Stopped")
    }
}
