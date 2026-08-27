package org.whatiscat.hifitest

import android.app.PendingIntent
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.res.ColorStateList
import android.graphics.Color
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbDeviceConnection
import android.hardware.usb.UsbManager
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.PerformanceHintManager
import android.os.PowerManager
import android.view.View
import android.widget.AdapterView
import android.widget.ArrayAdapter
import android.widget.SeekBar
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AppCompatActivity
import androidx.core.content.ContextCompat
import org.whatiscat.hifitest.databinding.ActivityUsbDacBinding
import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

class UsbDacActivity : AppCompatActivity() {

    companion object {
        private const val ACTION_USB_PERMISSION = "org.whatiscat.hifitest.USB_PERMISSION"
        private const val USB_CLASS_AUDIO = 1
    }

    private lateinit var binding: ActivityUsbDacBinding
    private lateinit var usbManager: UsbManager
    private lateinit var powerManager: PowerManager
    private var wakeLock: PowerManager.WakeLock? = null
    private var perfHintSession: Any? = null  // PerformanceHintManager.Session (API 31+)

    private val sampleRates = intArrayOf(44100, 48000, 96000, 192000, 384000)
    private val bitDepths = intArrayOf(16, 24, 32)

    private var devices: List<UsbDevice> = emptyList()
    private var selectedDevice: UsbDevice? = null
    private var requestedRate = 48000
    private var requestedDepth = 24
    private var sourceIsWav = false
    private var wavLoaded = false
    private var wavSampleRate = 0
    private var wavChannels = 0

    private var streaming = false
    private var pendingStart = false
    private var usbConnection: UsbDeviceConnection? = null

    private val handler = Handler(Looper.getMainLooper())
    private var seekBarDragging = false

    private val seekRunnable = object : Runnable {
        override fun run() {
            if (streaming && sourceIsWav && wavLoaded) {
                val total = UsbAudioHost.nativeGetWavTotalFrames()
                if (total > 0) {
                    val pos = UsbAudioHost.nativeGetWavPosition()
                    if (!seekBarDragging) {
                        binding.seekBar.max = total
                        binding.seekBar.progress = pos
                    }
                    binding.positionText.text = "${formatTime(pos)} / ${formatTime(total)}"
                }
                handler.postDelayed(this, 250)
            }
        }
    }

    private val logTimestamp = SimpleDateFormat("HH:mm:ss.SSS", Locale.US)
    private val statusOk = Color.rgb(76, 175, 80)
    private val statusIdle = Color.rgb(158, 158, 158)
    private val statusError = Color.rgb(244, 67, 54)

    private val permissionIntent: PendingIntent by lazy {
        PendingIntent.getBroadcast(
            this, 0, Intent(ACTION_USB_PERMISSION), PendingIntent.FLAG_IMMUTABLE,
        )
    }

    private val pickFile = registerForActivityResult(
        ActivityResultContracts.GetContent(),
    ) { uri -> if (uri != null) onFilePicked(uri) }

    private val permissionReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context, intent: Intent) {
            if (intent.action != ACTION_USB_PERMISSION) return
            val granted = intent.getBooleanExtra(UsbManager.EXTRA_PERMISSION_GRANTED, false)
            val device = intent.getParcelableExtra<UsbDevice>(UsbManager.EXTRA_DEVICE)
            if (granted && device != null) {
                appendLog("USB 权限已授予")
                onPermissionGranted(device)
            } else {
                appendLog("❌ USB 权限被拒绝")
            }
        }
    }

    private val detachReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context, intent: Intent) {
            if (intent.action != UsbManager.ACTION_USB_DEVICE_DETACHED) return
            val device = intent.getParcelableExtra<UsbDevice>(UsbManager.EXTRA_DEVICE)
            val affected = device == null || selectedDevice == null ||
                device.deviceId == selectedDevice!!.deviceId
            if (affected) {
                appendLog("⚠️ USB 设备已拔出")
                stopEngine()
                resetUiAfterStop()
            }
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        binding = ActivityUsbDacBinding.inflate(layoutInflater)
        setContentView(binding.root)

        usbManager = getSystemService(Context.USB_SERVICE) as UsbManager
        powerManager = getSystemService(Context.POWER_SERVICE) as PowerManager

        setupSpinners()
        setupButtons()
        refreshDevices()

        appendLog("USB DAC 直连就绪（libusb + UAC2 bit-perfect）")
    }

    override fun onResume() {
        super.onResume()
        ContextCompat.registerReceiver(
            this, permissionReceiver, IntentFilter(ACTION_USB_PERMISSION),
            ContextCompat.RECEIVER_NOT_EXPORTED,
        )
        ContextCompat.registerReceiver(
            this, detachReceiver, IntentFilter(UsbManager.ACTION_USB_DEVICE_DETACHED),
            ContextCompat.RECEIVER_NOT_EXPORTED,
        )
        // Fallback for devices where the permission broadcast is unreliable:
        // if we are still waiting and permission has since been granted, proceed.
        if (pendingStart && selectedDevice != null && usbManager.hasPermission(selectedDevice)) {
            onPermissionGranted(selectedDevice!!)
        }
    }

    override fun onPause() {
        super.onPause()
        try {
            unregisterReceiver(permissionReceiver)
            unregisterReceiver(detachReceiver)
        } catch (e: Exception) {
            // already unregistered
        }
    }

    override fun onDestroy() {
        stopEngine()
        super.onDestroy()
    }

    // ------------------------------------------------------------------ setup

    private fun setupSpinners() {
        val rateAdapter = ArrayAdapter(
            this, android.R.layout.simple_spinner_item,
            sampleRates.map { "${it} Hz" },
        ).apply { setDropDownViewResource(android.R.layout.simple_spinner_dropdown_item) }
        binding.sampleRateSpinner.adapter = rateAdapter
        binding.sampleRateSpinner.setSelection(1)  // 48000
        binding.sampleRateSpinner.onItemSelectedListener =
            object : AdapterView.OnItemSelectedListener {
                override fun onItemSelected(p: AdapterView<*>?, v: View?, pos: Int, id: Long) {
                    requestedRate = sampleRates[pos]
                }
                override fun onNothingSelected(p: AdapterView<*>?) = Unit
            }

        val depthAdapter = ArrayAdapter(
            this, android.R.layout.simple_spinner_item,
            bitDepths.map { "$it-bit" },
        ).apply { setDropDownViewResource(android.R.layout.simple_spinner_dropdown_item) }
        binding.bitDepthSpinner.adapter = depthAdapter
        binding.bitDepthSpinner.setSelection(1)  // 24-bit
        binding.bitDepthSpinner.onItemSelectedListener =
            object : AdapterView.OnItemSelectedListener {
                override fun onItemSelected(p: AdapterView<*>?, v: View?, pos: Int, id: Long) {
                    requestedDepth = bitDepths[pos]
                }
                override fun onNothingSelected(p: AdapterView<*>?) = Unit
            }

        val sourceAdapter = ArrayAdapter(
            this, android.R.layout.simple_spinner_item,
            arrayOf(getString(R.string.source_sine), getString(R.string.source_wav)),
        ).apply { setDropDownViewResource(android.R.layout.simple_spinner_dropdown_item) }
        binding.sourceSpinner.adapter = sourceAdapter
        binding.sourceSpinner.onItemSelectedListener =
            object : AdapterView.OnItemSelectedListener {
                override fun onItemSelected(p: AdapterView<*>?, v: View?, pos: Int, id: Long) {
                    sourceIsWav = pos == 1
                    binding.fileRow.visibility = if (sourceIsWav) View.VISIBLE else View.GONE
                    binding.seekRow.visibility = if (sourceIsWav) View.VISIBLE else View.GONE
                    appendLog("信号源：${if (sourceIsWav) "WAV 文件" else "1kHz 正弦波"}")
                }
                override fun onNothingSelected(p: AdapterView<*>?) = Unit
            }
    }

    private fun setupButtons() {
        binding.refreshButton.setOnClickListener { refreshDevices() }
        binding.startButton.setOnClickListener { onStartClicked() }
        binding.stopButton.setOnClickListener { onStopClicked() }
        binding.chooseFileButton.setOnClickListener {
            pickFile.launch("*/*")
        }
        binding.seekBar.setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
            override fun onProgressChanged(seekBar: SeekBar, progress: Int, fromUser: Boolean) {
                if (fromUser) {
                    UsbAudioHost.nativeSeekWav(progress)
                }
            }
            override fun onStartTrackingTouch(seekBar: SeekBar) {
                seekBarDragging = true
            }
            override fun onStopTrackingTouch(seekBar: SeekBar) {
                seekBarDragging = false
                UsbAudioHost.nativeSeekWav(seekBar.progress)
            }
        })
    }

    private fun refreshDevices() {
        devices = findAudioDevices()
        binding.deviceSpinner.onItemSelectedListener =
            object : AdapterView.OnItemSelectedListener {
                override fun onItemSelected(p: AdapterView<*>?, v: View?, pos: Int, id: Long) {
                    selectedDevice = devices.getOrNull(pos)
                    if (selectedDevice != null) {
                        val d = selectedDevice!!
                        appendLog("选择设备：${d.vendorId}:${d.productId} ${d.productName}")
                    }
                }
                override fun onNothingSelected(p: AdapterView<*>?) = Unit
            }
        binding.deviceSpinner.adapter = ArrayAdapter(
            this, android.R.layout.simple_spinner_item,
            if (devices.isEmpty()) listOf("未发现 USB 音频设备")
            else devices.map { "${it.vendorId}:${it.productId} ${it.productName}" },
        ).apply { setDropDownViewResource(android.R.layout.simple_spinner_dropdown_item) }

        appendLog(
            if (devices.isEmpty()) "未发现 USB 音频设备（连接 DAC 后刷新）"
            else "发现 ${devices.size} 个 USB 音频设备",
        )
    }

    private fun findAudioDevices(): List<UsbDevice> {
        val result = mutableListOf<UsbDevice>()
        for (dev in usbManager.deviceList.values) {
            for (i in 0 until dev.interfaceCount) {
                if (dev.getInterface(i).interfaceClass == USB_CLASS_AUDIO) {
                    result.add(dev)
                    break
                }
            }
        }
        return result
    }

    // ----------------------------------------------------------------- action

    private fun onStartClicked() {
        val dev = selectedDevice
        if (dev == null) {
            appendLog("❌ 请先选择 USB 设备")
            return
        }
        if (sourceIsWav && !wavLoaded) {
            appendLog("❌ 请先选择 WAV 文件，或将信号源切回「1kHz 正弦波」")
            return
        }
        pendingStart = true
        if (usbManager.hasPermission(dev)) {
            onPermissionGranted(dev)
        } else {
            appendLog("请求 USB 权限…")
            usbManager.requestPermission(dev, permissionIntent)
        }
    }

    private fun onPermissionGranted(device: UsbDevice) {
        if (!pendingStart) return
        pendingStart = false

        stopEngine()

        val conn = usbManager.openDevice(device)
        if (conn == null) {
            appendLog("❌ openDevice() 失败")
            setStatus(statusError, "打开失败")
            return
        }
        usbConnection = conn

        // In WAV mode the DAC runs at the file's native rate (bit-perfect);
        // otherwise the spinner rate is used.
        val targetRate = if (sourceIsWav && wavLoaded) wavSampleRate else requestedRate

        val forceS32 = binding.s32ContainerCheck.isChecked
        appendLog(
            "打开设备并配置 UAC2：$targetRate Hz / $requestedDepth-bit" +
                if (forceS32 && requestedDepth == 24) "（24-bit → 32-bit 容器）" else "",
        )
        val ok = UsbAudioHost.nativeOpen(
            conn.fileDescriptor, targetRate, requestedDepth, sourceIsWav, forceS32,
        )
        if (!ok) {
            appendLog("❌ 打开失败：${UsbAudioHost.nativeGetLastError()}")
            setStatus(statusError, "打开失败")
            closeConnection()
            return
        }

        val fb = UsbAudioHost.nativeGetFeedbackEndpoint()
        appendLog(
            "✅ 已打开：alt=${UsbAudioHost.nativeGetAltSetting()}，" +
                "subslot=${UsbAudioHost.nativeGetSubslot()}B，" +
                "位深=${UsbAudioHost.nativeGetBitResolution()}bit，" +
                "声道=${UsbAudioHost.nativeGetChannels()}，" +
                "maxPacket=${UsbAudioHost.nativeGetMaxPacket()}，" +
                "时钟ID=0x${UsbAudioHost.nativeGetClockId().toString(16)}，" +
                "feedback=${if (fb != 0) "0x" + fb.toString(16) + "（异步闭环）" else "无（同步开环）"}",
        )

        if (UsbAudioHost.nativeStart()) {
            streaming = true
            acquireWakeLock()
            startPerformanceHint()
            setControlsEnabled(false)
            setStatus(statusOk, "bit-perfect 播放中")
            appendLog(
                if (sourceIsWav) "▶ 开始播放 WAV（$targetRate Hz）"
                else "▶ 开始播放 1kHz 正弦波（$targetRate Hz）",
            )
            if (fb != 0) {
                // Feedback locks within a few milliseconds of streaming start;
                // report whether closed-loop pacing actually engaged.
                handler.postDelayed({
                    if (!streaming) return@postDelayed
                    val active = UsbAudioHost.nativeIsFeedbackActive()
                    appendLog(
                        if (active) "🔁 异步 feedback 闭环调速已生效"
                        else "⚠️ 反馈端点 0x${fb.toString(16)} 未返回有效采样率（保持开环）",
                    )
                }, 500)
            }
            if (sourceIsWav) {
                handler.post(seekRunnable)
            }
        } else {
            appendLog("❌ 启动失败：${UsbAudioHost.nativeGetLastError()}")
            setStatus(statusError, "启动失败")
            closeConnection()
        }
    }

    private fun onStopClicked() {
        stopEngine()
        resetUiAfterStop()
        appendLog("■ 已停止并释放 USB 设备")
    }

    private fun stopEngine() {
        handler.removeCallbacks(seekRunnable)
        UsbAudioHost.nativeStop()
        closeConnection()
        stopPerformanceHint()
        releaseWakeLock()
        streaming = false
    }

    private fun resetUiAfterStop() {
        setControlsEnabled(true)
        setStatus(statusIdle, "已停止")
    }

    private fun setControlsEnabled(enabled: Boolean) {
        binding.deviceSpinner.isEnabled = enabled
        binding.refreshButton.isEnabled = enabled
        binding.sampleRateSpinner.isEnabled = enabled
        binding.bitDepthSpinner.isEnabled = enabled
        binding.s32ContainerCheck.isEnabled = enabled
        binding.sourceSpinner.isEnabled = enabled
        binding.chooseFileButton.isEnabled = enabled
        binding.startButton.isEnabled = enabled
        binding.stopButton.isEnabled = !enabled
    }

    private fun closeConnection() {
        usbConnection?.close()
        usbConnection = null
    }

    @Suppress("DEPRECATION")
    private fun acquireWakeLock() {
        val lock = wakeLock ?: powerManager.newWakeLock(
            PowerManager.PARTIAL_WAKE_LOCK, "hifitest:usb-audio",
        ).also { wakeLock = it }
        if (!lock.isHeld) lock.acquire()
    }

    @Suppress("DEPRECATION")
    private fun releaseWakeLock() {
        val lock = wakeLock
        if (lock != null && lock.isHeld) lock.release()
    }

    private fun startPerformanceHint() {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.S) return
        try {
            val tid = UsbAudioHost.nativeGetAudioThreadId()
            if (tid <= 0) return
            val mgr = getSystemService(PerformanceHintManager::class.java) ?: return
            val session = mgr.createHintSession(intArrayOf(tid), 1_000_000L) ?: return
            session.updateTargetWorkDuration(1_000_000L)
            perfHintSession = session
            appendLog("性能提示已启用（音频线程 TID=$tid）")
        } catch (e: Exception) {
            appendLog("性能提示不可用：${e.message}")
        }
    }

    private fun stopPerformanceHint() {
        val s = perfHintSession
        perfHintSession = null
        if (s != null && Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            try {
                (s as PerformanceHintManager.Session).close()
            } catch (e: Exception) {
                // ignore
            }
        }
    }

    // -------------------------------------------------------------------- wav

    private fun onFilePicked(uri: Uri) {
        val file = copyUriToCache(uri) ?: return
        val ok = UsbAudioHost.nativeLoadWavFile(file.absolutePath)
        if (!ok) {
            wavLoaded = false
            appendLog("❌ WAV 加载失败：${UsbAudioHost.nativeGetLastError()}")
            binding.fileInfoText.text = getString(R.string.file_none)
            return
        }
        wavLoaded = true
        wavSampleRate = UsbAudioHost.nativeGetWavSampleRate()
        wavChannels = UsbAudioHost.nativeGetWavChannels()
        val totalFrames = UsbAudioHost.nativeGetWavTotalFrames()
        binding.seekBar.max = totalFrames.coerceAtLeast(1)
        binding.seekBar.progress = 0
        binding.seekBar.isEnabled = true
        binding.positionText.text = "00:00 / ${formatTime(totalFrames)}"
        appendLog("已加载 WAV：$wavSampleRate Hz · $wavChannels 声道 · 时长 ${formatTime(totalFrames)}")
        binding.fileInfoText.text = "已加载：$wavSampleRate Hz · $wavChannels 声道"
    }

    private fun copyUriToCache(uri: Uri): File? {
        return try {
            val input = contentResolver.openInputStream(uri) ?: return null
            val outFile = File(cacheDir, "test_audio.wav")
            input.use { ins -> outFile.outputStream().use { outs -> ins.copyTo(outs) } }
            outFile
        } catch (e: Exception) {
            appendLog("❌ 读取文件失败：${e.message}")
            null
        }
    }

    // --------------------------------------------------------------------- ui

    private fun formatTime(frames: Int): String {
        val secs = if (wavSampleRate > 0) frames / wavSampleRate else 0
        return String.format(Locale.US, "%02d:%02d", secs / 60, secs % 60)
    }

    private fun setStatus(color: Int, text: String) {
        binding.statusDot.backgroundTintList = ColorStateList.valueOf(color)
        binding.statusText.text = text
        binding.statusText.setTextColor(color)
    }

    private fun appendLog(message: String) {
        val line = "[${logTimestamp.format(Date())}] $message\n"
        binding.logText.append(line)
        val log = binding.logText.text
        if (log.length > 12000) {
            binding.logText.text = log.subSequence(log.length - 8000, log.length)
        }
        binding.logScroll.post { binding.logScroll.fullScroll(View.FOCUS_DOWN) }
    }
}
