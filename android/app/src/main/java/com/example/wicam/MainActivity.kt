package com.example.wicam

import android.Manifest
import android.annotation.SuppressLint
import android.app.Activity
import android.content.Intent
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
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong
import java.util.concurrent.locks.ReentrantLock
import kotlin.concurrent.thread
import kotlin.concurrent.withLock

class MainActivity : Activity() {
    private lateinit var label: TextView
    private var server: ServerSocket? = null
    private var client: Socket? = null
    private val perms = arrayOf(Manifest.permission.CAMERA, Manifest.permission.RECORD_AUDIO)

    private class Packet(val type: Int, val pts: Long, val data: ByteArray)

    override fun onCreate(state: Bundle?) {
        super.onCreate(state)
        label = TextView(this).apply { textSize = 24f; setPadding(48, 96, 48, 48) }
        setContentView(label)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        if (perms.all { checkSelfPermission(it) == PackageManager.PERMISSION_GRANTED }) start()
        else requestPermissions(perms, 1)
    }

    override fun onRequestPermissionsResult(c: Int, p: Array<out String>, r: IntArray) {
        super.onRequestPermissionsResult(c, p, r)
        if (c == 1) {
            if (r.size == perms.size && r.all { it == PackageManager.PERMISSION_GRANTED }) start()
            else label.text = "需要摄像头和麦克风权限"
        }
    }

    override fun onDestroy() {
        stopService(Intent(this, KeepAliveService::class.java))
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
        if (Build.VERSION.SDK_INT >= 33 &&
            checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) !=
            PackageManager.PERMISSION_GRANTED
        ) {
            requestPermissions(arrayOf(Manifest.permission.POST_NOTIFICATIONS), 2)
        }
        startForegroundService(Intent(this, KeepAliveService::class.java))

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
                            show("正在传输（视频 + 音频）", code)
                            stream(c)
                        }
                    } catch (e: Exception) {
                        android.util.Log.w("WiCam", e)
                    } finally {
                        runCatching { c.close() }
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
        val running = AtomicBoolean(true)
        val worker = HandlerThread("camera").apply { start() }
        val handler = Handler(worker.looper)

        val qLock = ReentrantLock()
        val qCond = qLock.newCondition()
        val audioQ = ArrayDeque<Packet>()
        val videoQ = ArrayDeque<Packet>()
        val t0 = SystemClock.elapsedRealtime()
        val lastSendMs = AtomicLong(t0)

        val sendThread = thread {
            try {
                while (running.get()) {
                    val pkt = qLock.withLock {
                        while (running.get() && audioQ.isEmpty() && videoQ.isEmpty()) qCond.await()
                        if (!running.get()) null
                        else if (audioQ.isNotEmpty()) audioQ.removeFirst()
                        else videoQ.removeFirst()
                    } ?: break
                    out.writeByte(pkt.type)
                    out.writeLong(pkt.pts)
                    out.writeInt(pkt.data.size)
                    out.write(pkt.data)
                    out.flush()
                    lastSendMs.set(SystemClock.elapsedRealtime())
                }
            } catch (e: Exception) {
                android.util.Log.w("WiCam", e)
            } finally {
                running.set(false)
                qLock.withLock { qCond.signalAll() }
                runCatching { socket.close() }
            }
        }

        val audioThread = thread {
            val minBuf = AudioRecord.getMinBufferSize(
                48000, AudioFormat.CHANNEL_IN_MONO, AudioFormat.ENCODING_PCM_16BIT
            )
            val rec = AudioRecord(
                MediaRecorder.AudioSource.MIC, 48000,
                AudioFormat.CHANNEL_IN_MONO, AudioFormat.ENCODING_PCM_16BIT,
                maxOf(minBuf * 2, 1920 * 8)
            )
            if (rec.state != AudioRecord.STATE_INITIALIZED) {
                rec.release()
                return@thread
            }
            val buf = ByteArray(1920)
            try {
                rec.startRecording()
                while (running.get()) {
                    val n = rec.read(buf, 0, buf.size)
                    if (n > 0) {
                        val even = n and 1.inv()
                        if (even > 0) {
                            val pkt = Packet(2, SystemClock.elapsedRealtime() - t0, buf.copyOf(even))
                            qLock.withLock {
                                while (audioQ.size >= 25) audioQ.removeFirst()
                                audioQ.addLast(pkt)
                                qCond.signal()
                            }
                        }
                    } else if (n < 0) break
                }
            } catch (e: Exception) {
                android.util.Log.w("WiCam", e)
            } finally {
                runCatching { rec.stop() }
                rec.release()
            }
        }

        try {
            codec.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
            val input = codec.createInputSurface().also { surface = it }
            codec.start()

            manager.openCamera(id, object : CameraDevice.StateCallback() {
                override fun onOpened(d: CameraDevice) {
                    if (!running.get()) { d.close(); return }
                    camera = d
                    val request = d.createCaptureRequest(CameraDevice.TEMPLATE_RECORD).apply {
                        addTarget(input)
                        set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, Range(30, 30))
                    }
                    @Suppress("DEPRECATION")
                    d.createCaptureSession(listOf(input), object : CameraCaptureSession.StateCallback() {
                        override fun onConfigured(s: CameraCaptureSession) {
                            if (running.get()) runCatching { s.setRepeatingRequest(request.build(), null, handler) }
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
            var dropUntilKey = false
            while (running.get()) {
                if (SystemClock.elapsedRealtime() - lastSendMs.get() > 4000) throw IOException("发送超时")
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
                if (dropUntilKey && !key) continue
                val payload = if (key) config + data else data
                val pkt = Packet(1, SystemClock.elapsedRealtime() - t0, payload)
                var needSync = false
                qLock.withLock {
                    if (videoQ.size >= 15) {
                        videoQ.clear()
                        if (!key) {
                            dropUntilKey = true
                            needSync = true
                        }
                    }
                    if (!dropUntilKey || key) {
                        dropUntilKey = false
                        videoQ.addLast(pkt)
                        qCond.signal()
                    }
                }
                if (needSync) {
                    runCatching {
                        codec.setParameters(Bundle().apply { putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0) })
                    }
                }
            }
        } finally {
            running.set(false)
            qLock.withLock { qCond.signalAll() }
            runCatching { socket.close() }
            camera?.close()
            runCatching { codec.stop() }
            codec.release()
            surface?.release()
            worker.quitSafely()
            runCatching { sendThread.join(1000) }
            runCatching { audioThread.join(1000) }
        }
    }
}
