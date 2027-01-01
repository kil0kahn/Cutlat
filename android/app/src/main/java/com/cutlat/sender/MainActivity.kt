package com.cutlat.sender

import android.Manifest
import android.app.Activity
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.content.res.ColorStateList
import android.graphics.Canvas
import android.graphics.Paint
import android.graphics.Path
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.view.Gravity
import android.widget.ImageView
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
        private const val KEY_DARK_MODE = "dark_mode"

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

    // ---- Windows-app design tokens (match linein_passthrough.cpp) ----
    private val cGreen = 0xFF76B900.toInt()
    private val cGreenDark = 0xFF60A800.toInt()
    private val cRed = 0xFFC42B1C.toInt()
    private var dark = false
    private val cBg get() = if (dark) 0xFF14181C.toInt() else 0xFFF4F6F8.toInt()
    private val cCard get() = if (dark) 0xFF1F252B.toInt() else 0xFFFFFFFF.toInt()
    private val cCardBorder get() = if (dark) 0xFF38424C.toInt() else 0xFFD4DCE4.toInt()
    private val cFieldFill get() = if (dark) 0xFF1A1F24.toInt() else 0xFFF0F3F6.toInt()
    private val cFieldBorder get() = if (dark) 0xFF46515C.toInt() else 0xFFD0D8E0.toInt()
    private val cText get() = if (dark) 0xFFE8EEF2.toInt() else 0xFF182028.toInt()
    private val cTextMuted get() = if (dark) 0xFFA9B6C0.toInt() else 0xFF5A6772.toInt()
    private val cHdrA = 0xFF182616.toInt()
    private val cHdrB = 0xFF263B20.toInt()
    private val cStatusBar get() = if (dark) 0xFF262E36.toInt() else 0xFFE8EDF1.toInt()


    private fun rounded(fill: Int, stroke: Int, radiusDp: Float, dp: Float): GradientDrawable {
        return GradientDrawable().apply {
            shape = GradientDrawable.RECTANGLE
            cornerRadius = radiusDp * dp
            setColor(fill)
            if (stroke != 0) setStroke(maxOf(1, dp.toInt()), stroke)
        }
    }

    private fun makeCard(title: String?, dp: Float): LinearLayout {
        return LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            background = rounded(cCard, cCardBorder, 6f, dp)
            val p = (14 * dp).toInt()
            setPadding(p, (12 * dp).toInt(), p, p)
            layoutParams = LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT
            ).apply { bottomMargin = (10 * dp).toInt() }

            if (title != null) {
                val row = LinearLayout(context).apply {
                    orientation = LinearLayout.HORIZONTAL
                    gravity = Gravity.CENTER_VERTICAL
                    setPadding(0, 0, 0, (10 * dp).toInt())
                }
                row.addView(View(context).apply {
                    setBackgroundColor(cGreen)
                    layoutParams = LinearLayout.LayoutParams((3 * dp).toInt(), (14 * dp).toInt()).apply {
                        marginEnd = (8 * dp).toInt()
                    }
                })
                row.addView(TextView(context).apply {
                    text = title.uppercase()
                    setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f)
                    setTypeface(typeface, Typeface.BOLD)
                    letterSpacing = 0.04f
                    setTextColor(cText)
                })
                addView(row)
            }
        }
    }

    private fun makeLabel(text: String, dp: Float): TextView {
        return TextView(this).apply {
            this.text = text
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f)
            setTextColor(cTextMuted)
            setPadding(0, 0, 0, (4 * dp).toInt())
        }
    }

    private fun styleField(e: EditText, dp: Float) {
        e.background = rounded(cFieldFill, cFieldBorder, 6f, dp)
        e.setTextColor(cText)
        e.setHintTextColor(if (dark) 0xFF7C8A96.toInt() else 0xFF98A4AE.toInt())
        e.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14f)
        e.setPadding((10 * dp).toInt(), 0, (10 * dp).toInt(), 0)
        e.minHeight = (40 * dp).toInt()
        e.highlightColor = 0x5576B900
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            e.textCursorDrawable = GradientDrawable().apply {
                setColor(cGreen); setSize(maxOf(2, (2 * dp).toInt()), 0)
            }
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

        dark = prefs.getBoolean(KEY_DARK_MODE, false)
        val dp = resources.displayMetrics.density
        val gap = (10 * dp).toInt()
        val green = ColorStateList.valueOf(cGreen)

        @Suppress("DEPRECATION")
        window.statusBarColor = cHdrA
        @Suppress("DEPRECATION")
        window.navigationBarColor = cStatusBar
        @Suppress("DEPRECATION")
        window.decorView.systemUiVisibility = if (dark) 0 else View.SYSTEM_UI_FLAG_LIGHT_NAVIGATION_BAR

        val outer = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setBackgroundColor(cBg)
            fitsSystemWindows = true
        }

        // --- Dark forest-olive header banner with icon, title, status pill ---
        val header = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            background = GradientDrawable(GradientDrawable.Orientation.TL_BR, intArrayOf(cHdrA, cHdrB))
            setPadding((16 * dp).toInt(), (14 * dp).toInt(), (16 * dp).toInt(), (14 * dp).toInt())
        }
        header.addView(ImageView(this).apply {
            setImageResource(R.mipmap.ic_launcher)
            layoutParams = LinearLayout.LayoutParams((42 * dp).toInt(), (42 * dp).toInt()).apply {
                marginEnd = (12 * dp).toInt()
            }
        })
        val titleCol = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            layoutParams = LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f)
        }
        titleCol.addView(TextView(this).apply {
            text = "Cutlat Audio Sender"
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 18f)
            setTypeface(typeface, Typeface.BOLD)
            setTextColor(0xFFFFFFFF.toInt())
            isSingleLine = true
        })
        titleCol.addView(TextView(this).apply {
            text = "48 kHz / 16-bit PCM over Wi-Fi UDP (CTLT)"
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 11.5f)
            setTextColor(0xFFBCD0B6.toInt())
            isSingleLine = true
            setPadding(0, (2 * dp).toInt(), 0, 0)
        })
        header.addView(titleCol)
        header.addView(ThemeIconView(this, dark, dp).apply {
            contentDescription = if (dark) "Switch to light mode" else "Switch to dark mode"
            background = rounded(0x22FFFFFF, 0x44FFFFFF, 8f, dp)
            isClickable = true
            setOnClickListener {
                prefs.edit().putBoolean(KEY_DARK_MODE, !dark).apply()
                recreate()
            }
            layoutParams = LinearLayout.LayoutParams((40 * dp).toInt(), (40 * dp).toInt())
        })
        outer.addView(header)

        val root = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            val p = (14 * dp).toInt()
            setPadding(p, p, p, p)
        }

        // --- Card 1: Network & Framing ---
        val netCard = makeCard("Network & Framing", dp)

        val addrRow = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
        val ipCol = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            layoutParams = LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 2.2f).apply {
                marginEnd = gap
            }
        }
        ipCol.addView(makeLabel("Windows PC IP", dp))
        ipInput = EditText(this).apply {
            setText(savedIp)
            hint = DEFAULT_IP
            inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_VARIATION_URI
            isSingleLine = true
        }
        styleField(ipInput, dp)
        ipCol.addView(ipInput)

        val portCol = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            layoutParams = LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1.0f)
        }
        portCol.addView(makeLabel("UDP Port", dp))
        portInput = EditText(this).apply {
            setText(savedPort.toString())
            hint = DEFAULT_PORT.toString()
            inputType = InputType.TYPE_CLASS_NUMBER
            isSingleLine = true
        }
        styleField(portInput, dp)
        portCol.addView(portInput)

        addrRow.addView(ipCol)
        addrRow.addView(portCol)
        netCard.addView(addrRow)

        netCard.addView(makeLabel("UDP Packet Size (MTU Tuning)", dp).apply {
            setPadding(0, gap, 0, (4 * dp).toInt())
        })
        pktSpinner = Spinner(this).apply {
            adapter = ArrayAdapter(
                this@MainActivity,
                android.R.layout.simple_spinner_dropdown_item,
                PACKET_LABELS
            )
            background = rounded(cFieldFill, cFieldBorder, 6f, dp)
            setPadding((6 * dp).toInt(), 0, (6 * dp).toInt(), 0)
            minimumHeight = (40 * dp).toInt()
            val initIdx = PACKET_FRAME_OPTIONS.indexOf(selectedPacketFrames).coerceAtLeast(0)
            setSelection(initIdx)
            onItemSelectedListener = object : AdapterView.OnItemSelectedListener {
                override fun onItemSelected(parent: AdapterView<*>?, view: View?, position: Int, id: Long) {
                    (view as? TextView)?.apply {
                        setTextColor(cText)
                        setTextSize(TypedValue.COMPLEX_UNIT_SP, 13f)
                    }
                    selectedPacketFrames = PACKET_FRAME_OPTIONS[position]
                    prefs.edit().putInt(KEY_PKT_FRAMES, selectedPacketFrames).apply()
                }
                override fun onNothingSelected(parent: AdapterView<*>?) {}
            }
        }
        netCard.addView(pktSpinner, LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, (40 * dp).toInt()))
        root.addView(netCard)

        // --- Card 2: Audio & Power ---
        val audioCard = makeCard("Audio & Power Saving", dp)
        volLabel = TextView(this).apply {
            text = "Stream Volume: $savedManualVol%  (100% = bit-perfect)"
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 13f)
            setTextColor(cText)
            setPadding(0, 0, 0, (4 * dp).toInt())
        }
        volSeekBar = SeekBar(this).apply {
            max = 100
            progress = savedManualVol
            progressTintList = green
            thumbTintList = green
            secondaryProgressTintList = green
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
        audioCard.addView(volLabel)
        audioCard.addView(volSeekBar)

        autoStopCheck = CheckBox(this).apply {
            text = "Auto-stop after 30 min silence (saves battery)"
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 13f)
            setTextColor(cText)
            buttonTintList = green
            isChecked = savedAutoStop
            setPadding((6 * dp).toInt(), 0, 0, 0)
            setOnCheckedChangeListener { _, isChecked ->
                prefs.edit().putBoolean(KEY_IDLE_AUTO_STOP, isChecked).apply()
            }
        }
        audioCard.addView(autoStopCheck, LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT
        ).apply { topMargin = gap })
        root.addView(audioCard)

        // --- Card 3: Live Telemetry ---
        val liveCard = makeCard("Live Telemetry", dp)
        statusView = TextView(this).apply {
            text = "State: Stopped"
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 14f)
            setTextColor(cText)
            typeface = Typeface.MONOSPACE
        }
        detailView = TextView(this).apply {
            text = "Rate: 0 pkt/s  |  Silence DTX: Ready"
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f)
            setTextColor(cTextMuted)
            typeface = Typeface.MONOSPACE
            setPadding(0, (4 * dp).toInt(), 0, 0)
        }
        val telemetryPill = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            background = rounded(cFieldFill, cFieldBorder, 5f, dp)
            setPadding((10 * dp).toInt(), (8 * dp).toInt(), (10 * dp).toInt(), (8 * dp).toInt())
        }
        telemetryPill.addView(statusView)
        telemetryPill.addView(detailView)
        liveCard.addView(telemetryPill)
        root.addView(liveCard)

        outer.addView(ScrollView(this).apply {
            isFillViewport = true
            addView(root)
        }, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f))

        // --- Persistent bottom action bar ---
        val bar = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setBackgroundColor(cStatusBar)
            setPadding((14 * dp).toInt(), (10 * dp).toInt(), (14 * dp).toInt(), (10 * dp).toInt())
        }
        toggleButton = Button(this).apply {
            text = "Start Streaming"
            isAllCaps = false
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 15f)
            setTypeface(typeface, Typeface.BOLD)
            setTextColor(0xFFFFFFFF.toInt())
            stateListAnimator = null
            setOnClickListener { onToggleClicked() }
        }
        bar.addView(toggleButton, LinearLayout.LayoutParams(0, (46 * dp).toInt(), 1f))
        bar.addView(TextView(this).apply {
            text = "Cutlat v2.5"
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 11f)
            setTextColor(cTextMuted)
            gravity = Gravity.END
            setPadding((12 * dp).toInt(), 0, 0, 0)
        })
        outer.addView(bar)

        setContentView(outer)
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
        toggleButton.background = rounded(if (active) cRed else cGreen, if (active) 0xFFE0584A.toInt() else 0xFF92D420.toInt(), 6f, resources.displayMetrics.density)
        val fieldAlpha = if (active) 0.55f else 1f
        ipInput.alpha = fieldAlpha; portInput.alpha = fieldAlpha; pktSpinner.alpha = fieldAlpha
        autoStopCheck.alpha = fieldAlpha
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

/** Vector sun / crescent-moon icon for the header theme toggle. Shows the mode you will switch TO. */
private class ThemeIconView(ctx: Context, private val isDark: Boolean, private val dpv: Float) : View(ctx) {
    private val p = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = 0xFFFFFFFF.toInt() }

    override fun onDraw(c: Canvas) {
        val cx = width / 2f
        val cy = height / 2f
        val r = minOf(width, height) * 0.19f
        if (isDark) {
            // Sun: solid disc with 8 rounded rays
            p.style = Paint.Style.FILL
            c.drawCircle(cx, cy, r, p)
            p.style = Paint.Style.STROKE
            p.strokeWidth = 1.8f * dpv
            p.strokeCap = Paint.Cap.ROUND
            for (i in 0 until 8) {
                val a = i * Math.PI / 4.0
                val dx = Math.cos(a).toFloat()
                val dy = Math.sin(a).toFloat()
                c.drawLine(cx + dx * r * 1.55f, cy + dy * r * 1.55f, cx + dx * r * 2.15f, cy + dy * r * 2.15f, p)
            }
        } else {
            // Crescent moon (disc minus offset disc) with two small stars
            val moon = Path().apply { addCircle(cx - r * 0.1f, cy + r * 0.1f, r * 1.7f, Path.Direction.CW) }
            val cut = Path().apply { addCircle(cx + r * 0.85f, cy - r * 0.55f, r * 1.5f, Path.Direction.CW) }
            val crescent = Path()
            crescent.op(moon, cut, Path.Op.DIFFERENCE)
            p.style = Paint.Style.FILL
            c.drawPath(crescent, p)
            c.drawCircle(cx + r * 1.2f, cy - r * 1.35f, r * 0.17f, p)
            c.drawCircle(cx + r * 1.85f, cy - r * 0.35f, r * 0.12f, p)
        }
    }
}
