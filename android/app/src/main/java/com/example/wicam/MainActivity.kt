package com.example.wicam

import android.Manifest
import android.annotation.SuppressLint
import android.app.Activity
import android.content.pm.PackageManager
import android.hardware.camera2.*
import android.media.*
import android.os.*
import android.util.Range
import android.view.Surface
import android.view.WindowManager
import android.widget.TextView
import java.io.*
import java.net.*
import kotlin.concurrent.thread

class MainActivity : Activity() {
    private lateinit var label: TextView
    private var server: ServerSocket? = null
    private var client: Socket? = null

    override fun onCreate(state: Bundle?) {
        super.onCreate(state)
        label = TextView(this).apply { textSize = 24f; setPadding(48, 96, 48, 48) }
        setContentView(label)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        if (checkSelfPermission(Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED) start()
        else requestPermissions(arrayOf(Manifest.permission.CAMERA), 1)
    }

    override fun onRequestPermissionsResult(c: Int, p: Array<out String>, r: IntArray) {
        if (r.firstOrNull() == PackageManager.PERMISSION_GRANTED) start()
        else label.text = "需要摄像头权限"
    }

    override fun onDestroy() {
        server?.close()
        client?.close()
        super.onDestroy()
    }

    private fun show(status: String, code: String) = runOnUiThread {
        val ip = NetworkInterface.getNetworkInterfaces().toList()
            .filter { it.name.startsWith("wlan") }
            .flatMap { it.inetAddresses.toList() }
            .firstOrNull { it is Inet4Address }?.hostAddress ?: "未连接 Wi-Fi"
        label.text = "IP：$ip\n配对码：$code\n\n$status"
    }

    private fun start() {
        val prefs = getSharedPreferences("wicam", MODE_PRIVATE)
        val code = prefs.getString("code", null) ?: (1000..9999).random().toString()
        prefs.edit().putString("code", code).apply()
        thread {
            try {
                val s = ServerSocket(8555).also { server = it }
                while (true) {
                    show("等待电脑连接", code)
                    val c = s.accept()
                    client = c
                    try {
                        c.soTimeout = 3000
                        val got = ByteArray(4)
                        DataInputStream(c.getInputStream()).readFully(got)
                        if (String(got) == code) {
                            show("正在传输", code)
                            stream(c)
                        }
                    } catch (e: Exception) {
                        android.util.Log.w("WiCam", e)
                    } finally {
                        c.close()
                    }
                }
            } catch (e: IOException) {
                android.util.Log.w("WiCam", e)
            }
        }
    }

    @SuppressLint("MissingPermission")
    private fun stream(socket: Socket) {
        socket.tcpNoDelay = true
        val out = DataOutputStream(BufferedOutputStream(socket.getOutputStream(), 1 shl 16))
        val manager = getSystemService(CameraManager::class.java)
        val id = manager.cameraIdList.first {
            manager.getCameraCharacteristics(it).get(CameraCharacteristics.LENS_FACING) ==
                CameraCharacteristics.LENS_FACING_BACK
        }
        out.writeInt(manager.getCameraCharacteristics(id).get(CameraCharacteristics.SENSOR_ORIENTATION) ?: 90)
        out.flush()

        val format = MediaFormat.createVideoFormat("video/avc", 1920, 1080).apply {
            setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface)
            setInteger(MediaFormat.KEY_BIT_RATE, 16_000_000)
            setInteger(MediaFormat.KEY_FRAME_RATE, 30)
            setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1)
            setInteger(MediaFormat.KEY_MAX_B_FRAMES, 0)
            setInteger(MediaFormat.KEY_COLOR_STANDARD, MediaFormat.COLOR_STANDARD_BT709)
            setInteger(MediaFormat.KEY_COLOR_RANGE, MediaFormat.COLOR_RANGE_LIMITED)
        }
        val codec = MediaCodec.createEncoderByType("video/avc")
        var surface: Surface? = null
        var camera: CameraDevice? = null
        @Volatile var active = true
        val worker = HandlerThread("camera").apply { start() }
        val handler = Handler(worker.looper)
        try {
            codec.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
            val input = codec.createInputSurface().also { surface = it }
            codec.start()

            manager.openCamera(id, object : CameraDevice.StateCallback() {
                override fun onOpened(d: CameraDevice) {
                    if (!active) { d.close(); return }
                    camera = d
                    val request = d.createCaptureRequest(CameraDevice.TEMPLATE_RECORD).apply {
                        addTarget(input)
                        set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, Range(30, 30))
                    }
                    @Suppress("DEPRECATION")
                    d.createCaptureSession(listOf(input), object : CameraCaptureSession.StateCallback() {
                        override fun onConfigured(s: CameraCaptureSession) {
                            if (active) runCatching { s.setRepeatingRequest(request.build(), null, handler) }
                        }
                        override fun onConfigureFailed(s: CameraCaptureSession) {}
                    }, handler)
                }
                override fun onDisconnected(d: CameraDevice) = d.close()
                override fun onError(d: CameraDevice, error: Int) = d.close()
            }, handler)

            val info = MediaCodec.BufferInfo()
            var config = ByteArray(0)
            var last = SystemClock.elapsedRealtime()
            while (true) {
                val i = codec.dequeueOutputBuffer(info, 100_000)
                if (i < 0) {
                    if (SystemClock.elapsedRealtime() - last > 5000) throw IOException("摄像头没有画面")
                    continue
                }
                last = SystemClock.elapsedRealtime()
                val buffer = codec.getOutputBuffer(i)!!
                buffer.position(info.offset)
                buffer.limit(info.offset + info.size)
                val data = ByteArray(info.size)
                buffer.get(data)
                codec.releaseOutputBuffer(i, false)
                if (info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG != 0) {
                    config = data
                    continue
                }
                val key = info.flags and MediaCodec.BUFFER_FLAG_KEY_FRAME != 0
                out.writeInt(data.size + if (key) config.size else 0)
                if (key) out.write(config)
                out.write(data)
                out.flush()
            }
        } finally {
            active = false
            camera?.close()
            runCatching { codec.stop() }
            codec.release()
            surface?.release()
            worker.quitSafely()
        }
    }
}
