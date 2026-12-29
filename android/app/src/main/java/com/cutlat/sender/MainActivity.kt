package com.cutlat.sender

import android.Manifest
import android.app.Activity
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.graphics.Typeface
import android.media.projection.MediaProjectionManager
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.text.InputType
import android.util.TypedValue
import android.view.View
import android.widget.AdapterView
import android.widget.ArrayAdapter
import android.widget.Button
import android.widget.CheckBox
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.SeekBar
import android.widget.Spinner
import android.widget.TextView
import android.widget.Toast

class MainActivity : Activity() {

    companion object {
        private const val PREFS_NAME = "cutlat_sender_prefs"
        private const val KEY_IP = "target_ip"
        private const val KEY_PORT = "target_port"
        private const val KEY_MANUAL_VOL = "manual_vol_pct"
        private const val KEY_PKT_FRAMES = "packet_frames"
        private const val KEY_IDLE_AUTO_STOP = "idle_auto_stop"

        private const val DEFAULT_IP = "192.168.1.105"
        private const val DEFAULT_PORT = 9090
        private const val DEFAULT_PKT_FRAMES = 360 // 7.5 ms (1452 B, optimal 1500 MTU)

        private const val REQ_PERMISSIONS = 100
        private const val REQ_MEDIA_PROJECTION = 101

        private val PACKET_FRAME_OPTIONS = intArrayOf(120, 240, 360, 480)
        private val PACKET_LABELS = arrayOf(
            "2.5 ms  (492 B • 400 pkt/s • Ultra-low delay)",
            "5.0 ms  (972 B • 200 pkt/s • Safe any MTU)",
            "7.5 ms  (1452 B • 133 pkt/s • Best 1500 MTU)",
            "10.0 ms (1932 B • 100 pkt/s • Jumbo MTU)"
        )
    }

    private lateinit var ipInput: EditText
    private lateinit var portInput: EditText
    private lateinit var pktSpinner: Spinner
    private lateinit var volLabel: TextView
    private lateinit var volSeekBar: SeekBar
    private lateinit var autoStopCheck: CheckBox
    private lateinit var toggleButton: Button
    private lateinit var statusView: TextView
    private lateinit var detailView: TextView

    private var selectedPacketFrames = DEFAULT_PKT_FRAMES

    private val handler = Handler(Looper.getMainLooper())
    private val uiRefresher = object : Runnable {
        override fun run() {
            updateUiState()
            handler.postDelayed(this, 500L)
        }
    }

    private fun makeSectionHeader(text: String, dp: Float): TextView {
        return TextView(this).apply {
            this.text = text.uppercase()
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f)
            setTypeface(typeface, Typeface.BOLD)
            alpha = 0.72f
            setPadding(0, (16 * dp).toInt(), 0, (6 * dp).toInt())
        }
    }

    private fun makeDivider(dp: Float): View {
        return View(this).apply {
            layoutParams = LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                maxOf(1, (1 * dp).toInt())
            ).apply {
                topMargin = (6 * dp).toInt()
                bottomMargin = (4 * dp).toInt()
            }
            setBackgroundColor(0x33888888)
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)

        val prefs = getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
        val savedIp = prefs.getString(KEY_IP, DEFAULT_IP) ?: DEFAULT_IP
        val savedPort = prefs.getInt(KEY_PORT, DEFAULT_PORT)
        val savedManualVol = prefs.getInt(KEY_MANUAL_VOL, 80).coerceIn(0, 100)
        val savedPktFrames = prefs.getInt(KEY_PKT_FRAMES, DEFAULT_PKT_FRAMES)
        val savedAutoStop = prefs.getBoolean(KEY_IDLE_AUTO_STOP, true)

        selectedPacketFrames = if (PACKET_FRAME_OPTIONS.contains(savedPktFrames)) savedPktFrames else DEFAULT_PKT_FRAMES
        AudioStreamService.streamVolumePercent.set(savedManualVol)

        val dp = resources.displayMetrics.density
        val pad = (20 * dp).toInt()
        val gap = (10 * dp).toInt()

        val root = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(pad, pad, pad, pad)
        }

        // --- Header ---
        val title = TextView(this).apply {
            text = "Cutlat Wi-Fi Audio Sender"
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 21f)
            setTypeface(typeface, Typeface.BOLD)
        }
        val subtitle = TextView(this).apply {
            text = "48 kHz / 16-bit Lossless Stereo PCM over UDP (CTLT)"
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f)
            alpha = 0.78f
            setPadding(0, (3 * dp).toInt(), 0, (6 * dp).toInt())
        }
        root.addView(title)
        root.addView(subtitle)
        root.addView(makeDivider(dp))

        // --- Section 1: Network & Packet Framing ---
        root.addView(makeSectionHeader("Network & Framing", dp))

        val addrRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
        }
        val ipCol = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            layoutParams = LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 2.2f).apply {
                marginEnd = (10 * dp).toInt()
            }
        }
        ipCol.addView(TextView(this).apply { text = "Windows PC IP" })
        ipInput = EditText(this).apply {
            setText(savedIp)
            hint = DEFAULT_IP
            inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_VARIATION_URI
            isSingleLine = true
        }
        ipCol.addView(ipInput)

        val portCol = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            layoutParams = LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1.0f)
        }
        portCol.addView(TextView(this).apply { text = "UDP Port" })
        portInput = EditText(this).apply {
            setText(savedPort.toString())
            hint = DEFAULT_PORT.toString()
            inputType = InputType.TYPE_CLASS_NUMBER
            isSingleLine = true
        }
        portCol.addView(portInput)

        addrRow.addView(ipCol)
        addrRow.addView(portCol)
        root.addView(addrRow)

        root.addView(TextView(this).apply {
            text = "UDP Packet Size (MTU Tuning)"
            setPadding(0, gap, 0, (4 * dp).toInt())
        })
        pktSpinner = Spinner(this).apply {
            adapter = ArrayAdapter(
                this@MainActivity,
                android.R.layout.simple_spinner_dropdown_item,
                PACKET_LABELS
            )
            val initIdx = PACKET_FRAME_OPTIONS.indexOf(selectedPacketFrames).coerceAtLeast(0)
            setSelection(initIdx)
            onItemSelectedListener = object : AdapterView.OnItemSelectedListener {
                override fun onItemSelected(parent: AdapterView<*>?, view: View?, position: Int, id: Long) {
                    selectedPacketFrames = PACKET_FRAME_OPTIONS[position]
                    prefs.edit().putInt(KEY_PKT_FRAMES, selectedPacketFrames).apply()
                }
                override fun onNothingSelected(parent: AdapterView<*>?) {}
            }
        }
        root.addView(pktSpinner)

        // --- Section 2: Audio & Power ---
        root.addView(makeSectionHeader("Audio & Power Saving", dp))

        volLabel = TextView(this).apply {
            text = "Stream Volume: $savedManualVol%  (100% = bit-perfect)"
            setPadding(0, (2 * dp).toInt(), 0, (4 * dp).toInt())
        }
        volSeekBar = SeekBar(this).apply {
            max = 100
            progress = savedManualVol
            setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
                override fun onProgressChanged(seekBar: SeekBar?, progress: Int, fromUser: Boolean) {
                    if (fromUser) {
                        AudioStreamService.streamVolumePercent.set(progress)
                        prefs.edit().putInt(KEY_MANUAL_VOL, progress).apply()
                        updateVolumeUi()
                    }
                }
                override fun onStartTrackingTouch(seekBar: SeekBar?) {}
                override fun onStopTrackingTouch(seekBar: SeekBar?) {}
            })
        }
        root.addView(volLabel)
        root.addView(volSeekBar)

        autoStopCheck = CheckBox(this).apply {
            text = "Auto-stop after 30 min silence (saves battery)"
            isChecked = savedAutoStop
            setPadding(0, gap, 0, 0)
            setOnCheckedChangeListener { _, isChecked ->
                prefs.edit().putBoolean(KEY_IDLE_AUTO_STOP, isChecked).apply()
            }
        }
        root.addView(autoStopCheck)

        // --- Primary Action ---
        toggleButton = Button(this).apply {
            text = "Start Streaming"
            setOnClickListener { onToggleClicked() }
        }
        val btnParams = LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT,
            LinearLayout.LayoutParams.WRAP_CONTENT
        ).apply {
            topMargin = (18 * dp).toInt()
            bottomMargin = (14 * dp).toInt()
        }
        root.addView(toggleButton, btnParams)
        root.addView(makeDivider(dp))

        // --- Section 3: Live Telemetry ---
        root.addView(makeSectionHeader("Live Status", dp))

        statusView = TextView(this).apply {
            text = "State: Stopped"
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 15f)
            typeface = Typeface.MONOSPACE
        }
        detailView = TextView(this).apply {
            text = "Rate: 0 pkt/s  |  Silence DTX: Ready"
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 13.5f)
            typeface = Typeface.MONOSPACE
            alpha = 0.85f
            setPadding(0, (4 * dp).toInt(), 0, 0)
        }
        root.addView(statusView)
        root.addView(detailView)

        val scroll = ScrollView(this).apply {
            addView(root)
        }
        setContentView(scroll)
        updateUiState()
    }

    override fun onResume() {
        super.onResume()
        handler.post(uiRefresher)
    }

    override fun onPause() {
        handler.removeCallbacks(uiRefresher)
        super.onPause()
    }

    private fun onToggleClicked() {
        if (AudioStreamService.isStreaming.get()) {
            val stopIntent = Intent(this, AudioStreamService::class.java).apply {
                action = AudioStreamService.ACTION_STOP
            }
            startService(stopIntent)
            updateUiState()
            return
        }

        val ip = ipInput.text.toString().trim()
        val port = portInput.text.toString().trim().toIntOrNull()
        if (ip.isEmpty() || port == null || port !in 1024..65535) {
            Toast.makeText(this, "Enter a valid IP and UDP port (1024-65535)", Toast.LENGTH_SHORT).show()
            return
        }

        getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit()
            .putString(KEY_IP, ip)
            .putInt(KEY_PORT, port)
            .putInt(KEY_PKT_FRAMES, selectedPacketFrames)
            .putBoolean(KEY_IDLE_AUTO_STOP, autoStopCheck.isChecked)
            .apply()

        if (!ensurePermissions()) return
        requestMediaProjection()
    }

    private fun ensurePermissions(): Boolean {
        val needed = mutableListOf<String>()
        if (checkSelfPermission(Manifest.permission.RECORD_AUDIO) != PackageManager.PERMISSION_GRANTED) {
            needed.add(Manifest.permission.RECORD_AUDIO)
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU &&
            checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED
        ) {
            needed.add(Manifest.permission.POST_NOTIFICATIONS)
        }
        if (needed.isNotEmpty()) {
            requestPermissions(needed.toTypedArray(), REQ_PERMISSIONS)
            return false
        }
        return true
    }

    private fun requestMediaProjection() {
        val mpm = getSystemService(Context.MEDIA_PROJECTION_SERVICE) as MediaProjectionManager
        @Suppress("DEPRECATION")
        startActivityForResult(mpm.createScreenCaptureIntent(), REQ_MEDIA_PROJECTION)
    }

    override fun onRequestPermissionsResult(
        requestCode: Int,
        permissions: Array<out String>,
        grantResults: IntArray
    ) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults)
        if (requestCode == REQ_PERMISSIONS) {
            if (checkSelfPermission(Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED) {
                requestMediaProjection()
            } else {
                Toast.makeText(this, "RECORD_AUDIO permission is required", Toast.LENGTH_LONG).show()
            }
        }
    }

    @Deprecated("Deprecated in Java")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        @Suppress("DEPRECATION")
        super.onActivityResult(requestCode, resultCode, data)
        if (requestCode == REQ_MEDIA_PROJECTION) {
            if (resultCode == RESULT_OK && data != null) {
                val ip = ipInput.text.toString().trim().ifEmpty { DEFAULT_IP }
                val port = portInput.text.toString().trim().toIntOrNull() ?: DEFAULT_PORT
                val intent = Intent(this, AudioStreamService::class.java).apply {
                    action = AudioStreamService.ACTION_START
                    putExtra(AudioStreamService.EXTRA_RESULT_CODE, resultCode)
                    putExtra(AudioStreamService.EXTRA_RESULT_DATA, data)
                    putExtra(AudioStreamService.EXTRA_TARGET_IP, ip)
                    putExtra(AudioStreamService.EXTRA_TARGET_PORT, port)
                    putExtra(AudioStreamService.EXTRA_PACKET_FRAMES, selectedPacketFrames)
                    putExtra(AudioStreamService.EXTRA_IDLE_AUTO_STOP, autoStopCheck.isChecked)
                }
                startForegroundService(intent)
                updateUiState()
            } else {
                Toast.makeText(this, "Audio capture consent was cancelled", Toast.LENGTH_SHORT).show()
            }
        }
    }

    private fun updateVolumeUi() {
        val pct = AudioStreamService.streamVolumePercent.get()
        if (volSeekBar.progress != pct) {
            volSeekBar.progress = pct
        }
        volLabel.text = if (pct == 100) {
            "Stream Volume: 100%  (bit-perfect)"
        } else {
            "Stream Volume: $pct%"
        }
    }

    private fun updateUiState() {
        val active = AudioStreamService.isStreaming.get()
        toggleButton.text = if (active) "Stop Streaming" else "Start Streaming"
        ipInput.isEnabled = !active
        portInput.isEnabled = !active
        pktSpinner.isEnabled = !active
        autoStopCheck.isEnabled = !active

        statusView.text = "State: ${AudioStreamService.statusText.get()}"
        val pps = AudioStreamService.packetsPerSec.get()
        val frames = if (active) AudioStreamService.activePacketFrames.get() else selectedPacketFrames
        val msStr = String.format("%.1f", frames / 48.0)
        val powerMode = when {
            !active -> "Idle"
            AudioStreamService.isIdleSleep.get() -> "DTX Sleep"
            else -> "Active"
        }
        detailView.text = "Rate: $pps pkt/s  |  Frame: $msStr ms  |  $powerMode"
        updateVolumeUi()
    }
}
