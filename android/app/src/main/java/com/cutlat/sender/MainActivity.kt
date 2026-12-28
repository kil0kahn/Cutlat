package com.cutlat.sender

import android.Manifest
import android.app.Activity
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.media.AudioManager
import android.media.projection.MediaProjectionManager
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.text.InputType
import android.util.TypedValue
import android.widget.Button
import android.widget.CheckBox
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.SeekBar
import android.widget.TextView
import android.widget.Toast

class MainActivity : Activity() {

    companion object {
        private const val PREFS_NAME = "cutlat_sender_prefs"
        private const val KEY_IP = "target_ip"
        private const val KEY_PORT = "target_port"
        private const val KEY_FOLLOW_VOL = "follow_phone_vol"
        private const val KEY_MANUAL_VOL = "manual_vol_pct"
        private const val DEFAULT_IP = "192.168.1.105"
        private const val DEFAULT_PORT = 9090

        private const val REQ_PERMISSIONS = 100
        private const val REQ_MEDIA_PROJECTION = 101
    }

    private lateinit var ipInput: EditText
    private lateinit var portInput: EditText
    private lateinit var followVolCheck: CheckBox
    private lateinit var volLabel: TextView
    private lateinit var volSeekBar: SeekBar
    private lateinit var toggleButton: Button
    private lateinit var statusView: TextView
    private lateinit var ppsView: TextView

    private val handler = Handler(Looper.getMainLooper())
    private val uiRefresher = object : Runnable {
        override fun run() {
            updateUiState()
            handler.postDelayed(this, 500L)
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        volumeControlStream = AudioManager.STREAM_MUSIC

        val prefs = getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
        val savedIp = prefs.getString(KEY_IP, DEFAULT_IP) ?: DEFAULT_IP
        val savedPort = prefs.getInt(KEY_PORT, DEFAULT_PORT)
        val savedFollowVol = prefs.getBoolean(KEY_FOLLOW_VOL, false)
        val savedManualVol = prefs.getInt(KEY_MANUAL_VOL, 80).coerceIn(0, 100)

        AudioStreamService.followPhoneVolume.set(savedFollowVol)
        AudioStreamService.manualVolumePercent.set(savedManualVol)

        val dp = resources.displayMetrics.density
        val pad = (24 * dp).toInt()
        val gap = (12 * dp).toInt()

        val root = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(pad, pad, pad, pad)
        }

        val title = TextView(this).apply {
            text = "Cutlat Wi-Fi Audio Sender"
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 22f)
        }

        val subtitle = TextView(this).apply {
            text = "48 kHz / 16-bit Stereo PCM • 5 ms UDP (CTLT)"
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 13f)
            setPadding(0, (4 * dp).toInt(), 0, (16 * dp).toInt())
        }

        val ipLabel = TextView(this).apply {
            text = "Windows PC IP Address"
        }
        ipInput = EditText(this).apply {
            setText(savedIp)
            hint = DEFAULT_IP
            inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_VARIATION_URI
            isSingleLine = true
        }

        val portLabel = TextView(this).apply {
            text = "UDP Port"
            setPadding(0, gap, 0, 0)
        }
        portInput = EditText(this).apply {
            setText(savedPort.toString())
            hint = DEFAULT_PORT.toString()
            inputType = InputType.TYPE_CLASS_NUMBER
            isSingleLine = true
        }

        followVolCheck = CheckBox(this).apply {
            text = "Follow Phone Volume Buttons"
            isChecked = savedFollowVol
            setPadding(0, gap, 0, 0)
            setOnCheckedChangeListener { _, isChecked ->
                AudioStreamService.followPhoneVolume.set(isChecked)
                prefs.edit().putBoolean(KEY_FOLLOW_VOL, isChecked).apply()
                updateVolumeUi()
            }
        }

        volLabel = TextView(this).apply {
            text = "Stream Volume: $savedManualVol%"
            setPadding(0, (8 * dp).toInt(), 0, (4 * dp).toInt())
        }

        volSeekBar = SeekBar(this).apply {
            max = 100
            progress = savedManualVol
            setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
                override fun onProgressChanged(seekBar: SeekBar?, progress: Int, fromUser: Boolean) {
                    if (fromUser) {
                        AudioStreamService.manualVolumePercent.set(progress)
                        prefs.edit().putInt(KEY_MANUAL_VOL, progress).apply()
                        volLabel.text = "Stream Volume: $progress%"
                    }
                }
                override fun onStartTrackingTouch(seekBar: SeekBar?) {}
                override fun onStopTrackingTouch(seekBar: SeekBar?) {}
            })
        }

        toggleButton = Button(this).apply {
            text = "Start Streaming"
            setOnClickListener { onToggleClicked() }
        }
        val btnParams = LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT,
            LinearLayout.LayoutParams.WRAP_CONTENT
        ).apply {
            topMargin = (20 * dp).toInt()
            bottomMargin = (20 * dp).toInt()
        }

        statusView = TextView(this).apply {
            text = "Status: Stopped"
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 16f)
        }

        ppsView = TextView(this).apply {
            text = "Rate: 0 packets/sec"
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 16f)
            setPadding(0, (6 * dp).toInt(), 0, 0)
        }

        root.addView(title)
        root.addView(subtitle)
        root.addView(ipLabel)
        root.addView(ipInput)
        root.addView(portLabel)
        root.addView(portInput)
        root.addView(followVolCheck)
        root.addView(volLabel)
        root.addView(volSeekBar)
        root.addView(toggleButton, btnParams)
        root.addView(statusView)
        root.addView(ppsView)

        setContentView(root)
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
                }
                startForegroundService(intent)
                updateUiState()
            } else {
                Toast.makeText(this, "Audio capture consent was cancelled", Toast.LENGTH_SHORT).show()
            }
        }
    }

    private fun updateVolumeUi() {
        val follow = AudioStreamService.followPhoneVolume.get()
        if (followVolCheck.isChecked != follow) {
            followVolCheck.isChecked = follow
        }
        volSeekBar.isEnabled = !follow
        if (follow) {
            val pct = if (AudioStreamService.isStreaming.get()) {
                AudioStreamService.effectiveVolumePercent.get()
            } else {
                val am = getSystemService(Context.AUDIO_SERVICE) as AudioManager
                val maxV = maxOf(1, am.getStreamMaxVolume(AudioManager.STREAM_MUSIC))
                ((am.getStreamVolume(AudioManager.STREAM_MUSIC) * 100) / maxV).coerceIn(0, 100)
            }
            volSeekBar.progress = pct
            volLabel.text = "Stream Volume (Phone): $pct%"
        } else {
            val pct = AudioStreamService.manualVolumePercent.get()
            volSeekBar.progress = pct
            volLabel.text = "Stream Volume (Manual): $pct%"
        }
    }

    private fun updateUiState() {
        val active = AudioStreamService.isStreaming.get()
        toggleButton.text = if (active) "Stop Streaming" else "Start Streaming"
        ipInput.isEnabled = !active
        portInput.isEnabled = !active
        statusView.text = "Status: ${AudioStreamService.statusText.get()}"
        ppsView.text = "Rate: ${AudioStreamService.packetsPerSec.get()} packets/sec"
        updateVolumeUi()
    }
}
