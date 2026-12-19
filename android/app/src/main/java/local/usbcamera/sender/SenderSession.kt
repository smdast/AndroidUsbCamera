package local.usbcamera.sender

import android.annotation.SuppressLint
import android.content.Context
import android.hardware.camera2.CameraCaptureSession
import android.hardware.camera2.CameraDevice
import android.hardware.camera2.CameraManager
import android.hardware.camera2.CaptureRequest
import android.hardware.camera2.params.OutputConfiguration
import android.hardware.camera2.params.SessionConfiguration
import android.media.AudioFormat
import android.media.AudioManager
import android.media.AudioRecord
import android.media.AudioTimestamp
import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaFormat
import android.media.MediaRecorder
import android.os.Build
import android.os.Handler
import android.os.HandlerThread
import android.os.SystemClock
import android.view.Surface
import java.io.Closeable
import java.io.DataInputStream
import java.io.DataOutputStream
import java.io.IOException
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.ServerSocket
import java.net.Socket
import java.net.SocketTimeoutException
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.security.MessageDigest
import java.security.SecureRandom
import java.util.concurrent.CompletableFuture
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference
import javax.crypto.Mac
import javax.crypto.spec.SecretKeySpec
import kotlin.concurrent.thread

private const val MAX_VIDEO = 2 * 1024 * 1024
private const val MAGIC = 0x55434131
private const val AUTH_MAGIC = 0x55435032
private const val ENROLL = 1
private const val RESUME = 2
private const val ENROLL_OPTIONS = 3
private const val RESUME_OPTIONS = 4
private const val ENROLL_HIGH_QUALITY = 5
private const val RESUME_HIGH_QUALITY = 6
private const val ENROLL_REAR_LENSES = 7
private const val RESUME_REAR_LENSES = 8
private const val ENROLL_DISPLAY_ROTATION = 9
private const val RESUME_DISPLAY_ROTATION = 10
private const val ACCEPTED = 1
private const val CHALLENGE = 2
private const val SECRET_BYTES = 32

internal class SenderSession(
    private val context: Context,
    private val lens: Int,
    private val displayRotation: () -> Int,
    private val link: Link,
    private val confirm: (SenderSession, String) -> Unit,
    code: String?,
    private val pairedToken: ByteArray?,
    private val remote: Boolean,
    private val mayStream: () -> Boolean,
    private val savePairing: (ByteArray) -> Boolean,
    private val status: (SenderSession, String, Boolean) -> Unit
) : Closeable {
    private val codeBytes = code?.toByteArray(Charsets.US_ASCII)
    private val random = SecureRandom()
    private val closed = AtomicBoolean()
    private val connections = mutableListOf<Closeable>()
    @Volatile var canListenAgain = false
        private set

    val approval = CompletableFuture<Boolean>()
    private data class Authenticated(val socket: Socket, val mode: Int)

    fun start() {
        thread(name = "usb-camera-session") {
            try {
                val deadline = SystemClock.elapsedRealtime() + 60_000
                val video: Authenticated
                val audio: Authenticated
                if (link == Link.ADB) {
                    val videoListener = listen(37170)
                    val audioListener = listen(37171)
                    canListenAgain = remote
                    video = accept(videoListener, if (remote) null else deadline)
                    audio = accept(audioListener, if (remote) SystemClock.elapsedRealtime() + 3_500 else deadline, video.mode)
                    videoListener.close()
                    audioListener.close()
                    if (pairedToken == null) enroll(video.socket)
                } else {
                    val address = localAddress(link) ?: throw IOException("選択した接続を確認してください。")
                    val local = LocalLink(address, link)
                    val videoListener = track(local.listener(37173))
                    val audioListener = track(local.listener(37174))
                    val discovery = track(local.discovery(pairedToken))
                    canListenAgain = remote
                    val socket = local.accept(videoListener, if (remote) null else deadline, pairedToken,
                        false, { track(it) }) { digits ->
                        confirm(this, digits)
                        runCatching { approval.get(60, TimeUnit.SECONDS) }.getOrDefault(false)
                    }
                    video = Authenticated(socket, 12)
                    videoListener.close()
                    discovery.close()
                    val token = pairedToken ?: enroll(socket)
                    val second = local.accept(audioListener, SystemClock.elapsedRealtime() + 6_000,
                        token, true, { track(it) }) { false }
                    audio = Authenticated(second, 12)
                    audioListener.close()
                }
                val extended = video.mode >= ENROLL_OPTIONS
                val rearLenses = video.mode >= ENROLL_REAR_LENSES
                val options = if (extended) {
                    video.socket.soTimeout = 3_000
                    try {
                        StreamOptions.read(DataInputStream(video.socket.getInputStream()), video.mode >= ENROLL_HIGH_QUALITY, rearLenses, video.mode >= 11)
                    } catch (failure: IOException) {
                        runCatching { video.socket.getOutputStream().write(0) }
                        throw failure
                    }
                } else StreamOptions()
                val micGranted = context.checkSelfPermission(android.Manifest.permission.RECORD_AUDIO) ==
                    android.content.pm.PackageManager.PERMISSION_GRANTED
                if (!micGranted && video.mode < 11) throw IOException("Windowsアプリを更新してください。")
                val negotiated = options.copy(microphone = options.microphone && micGranted)
                if (!mayStream()) throw IOException("USB配信通知が無効になりました。")
                val manager = context.getSystemService(CameraManager::class.java)
                val cameras = cameraCatalog(manager, options)
                if (extended) {
                    val output = video.socket.getOutputStream()
                    output.write(ACCEPTED)
                    if (rearLenses) output.write(cameras.keys.fold(0) { mask, camera -> mask or (1 shl camera) })
                }
                if (video.mode >= 11) video.socket.getOutputStream().write(if (negotiated.microphone) 1 else 0)
                if (!closed.get()) {
                    status(this, if (negotiated.microphone) "av" else "video", false)
                    stream(video.socket, audio.socket, manager, negotiated, cameras,
                        extended, rearLenses, video.mode >= ENROLL_DISPLAY_ROTATION)
                }
            } catch (failure: Exception) {
                finish(failure.message ?: "接続が終了しました。")
            } finally {
                close()
            }
        }
    }

    private fun <T : Closeable> track(connection: T): T {
        synchronized(connections) {
            if (closed.get()) {
                connection.close()
                throw IOException("停止しました。")
            }
            connections.add(connection)
        }
        return connection
    }

    private fun listen(port: Int): ServerSocket = track(ServerSocket()).apply {
        reuseAddress = true
        bind(InetSocketAddress(InetAddress.getByName("127.0.0.1"), port))
    }

    private fun accept(listener: ServerSocket, deadline: Long?, expectedMode: Int? = null): Authenticated {
        repeat(5) {
            val remaining = deadline?.minus(SystemClock.elapsedRealtime())
            if (remaining != null && remaining <= 0) throw IOException("PCとの接続がタイムアウトしました。")
            listener.soTimeout = remaining?.toInt() ?: 0
            val socket = try {
                track(listener.accept())
            } catch (_: SocketTimeoutException) {
                throw IOException(if (remote) "PCとの接続がタイムアウトしました。" else "PCとの接続待ちの時間が過ぎました。")
            }
            socket.tcpNoDelay = true
            val timeToRead = deadline?.minus(SystemClock.elapsedRealtime()) ?: 2_000L
            if (timeToRead <= 0) throw IOException("PCとの接続がタイムアウトしました。")
            socket.soTimeout = minOf(timeToRead.toInt(), 2_000)
            try {
                val mode = authenticate(socket, expectedMode)
                val accepted = mode != null && (deadline == null || SystemClock.elapsedRealtime() < deadline)
                socket.getOutputStream().write(if (accepted) ACCEPTED else 0)
                if (accepted && mode != null) return Authenticated(socket, mode)
            } catch (_: IOException) {
                // A partial handshake counts as one attempt.
            }
            synchronized(connections) { connections.remove(socket) }
            socket.close()
        }
        throw IOException("PCの登録または接続コードを確認して、「開始」を押し直してください。")
    }

    private fun authenticate(socket: Socket, expectedMode: Int?): Int? {
        val input = DataInputStream(socket.getInputStream())
        if (input.readInt() != AUTH_MAGIC) return null
        val mode = input.readUnsignedByte()
        if (expectedMode != null && expectedMode != mode) return null
        val valid = when (mode) {
            ENROLL, ENROLL_OPTIONS, ENROLL_HIGH_QUALITY, ENROLL_REAR_LENSES, ENROLL_DISPLAY_ROTATION, 11 -> {
                val expected = codeBytes ?: return null
                val supplied = ByteArray(expected.size)
                input.readFully(supplied)
                MessageDigest.isEqual(expected, supplied)
            }
            RESUME, RESUME_OPTIONS, RESUME_HIGH_QUALITY, RESUME_REAR_LENSES, RESUME_DISPLAY_ROTATION, 12 -> {
                val token = pairedToken ?: return null
                val nonce = ByteArray(SECRET_BYTES).also(random::nextBytes)
                DataOutputStream(socket.getOutputStream()).apply {
                    writeByte(CHALLENGE)
                    write(nonce)
                }
                val proof = ByteArray(SECRET_BYTES)
                input.readFully(proof)
                val mac = Mac.getInstance("HmacSHA256")
                mac.init(SecretKeySpec(token, "HmacSHA256"))
                MessageDigest.isEqual(mac.doFinal(nonce), proof)
            }
            else -> false
        }
        return mode.takeIf { valid }
    }

    private fun enroll(video: Socket): ByteArray {
        video.soTimeout = 3_000
        val token = ByteArray(SECRET_BYTES).also(random::nextBytes)
        val output = video.getOutputStream()
        output.write(token)
        if (video.getInputStream().read() != ACCEPTED) throw IOException("PCがペアリングを保存できませんでした。")
        if (closed.get() || !savePairing(token)) {
            output.write(0)
            throw IOException("Androidにペアリングを保存できませんでした。")
        }
        output.write(ACCEPTED)
        return token
    }

    private fun stream(
        video: Socket, audio: Socket, manager: CameraManager, options: StreamOptions,
        cameras: Map<Int, CameraSpec>, extended: Boolean, rearLenses: Boolean, followDisplay: Boolean
    ) {
        val requestedLens = AtomicInteger(if (options.camera == CAMERA_PHONE) cameraCode(lens) else options.camera)
        audio.soTimeout = 800
        val heartbeat = thread(name = "usb-camera-heartbeat") {
            try {
                val input = audio.getInputStream()
                var checkAt = SystemClock.elapsedRealtime() + 1_000
                while (!closed.get()) {
                    when (input.read()) {
                        0x48 -> Unit
                        0x4C -> {
                            if (!extended) throw IOException()
                            val next = input.read()
                            if (next !in CAMERA_FRONT..(if (rearLenses) CAMERA_TELEPHOTO else CAMERA_BACK)) throw IOException()
                            requestedLens.set(next)
                        }
                        else -> throw IOException()
                    }
                    val now = SystemClock.elapsedRealtime()
                    if (remote && now >= checkAt) {
                        if (!mayStream()) {
                            finish("USB配信通知が無効になりました。")
                            return@thread
                        }
                        checkAt = now + 1_000
                    }
                }
            } catch (_: IOException) {
                finish("接続が切れました。")
            }
        }
        val audioWorker = thread(name = "usb-camera-audio") {
            try {
                val output = DataOutputStream(audio.getOutputStream().buffered())
                if (options.microphone) captureAudio(output, options)
                else {
                    var sequence = 0
                    val tick = byteArrayOf(0)
                    while (!closed.get()) {
                        packet(output, 2, sequence++, System.nanoTime() / 1000, tick)
                        Thread.sleep(20)
                    }
                }
            } catch (failure: Exception) {
                finish(failure.message ?: "マイクの読み取りに失敗しました。")
            }
        }
        try {
            captureVideo(DataOutputStream(video.getOutputStream().buffered()), manager, options,
                cameras, requestedLens, extended, followDisplay)
        } finally {
            // The caller publishes any camera error and closes the sockets.
            if (closed.get()) {
                heartbeat.join(250)
                audioWorker.join(250)
            }
        }
    }

    @SuppressLint("MissingPermission")
    private fun captureAudio(output: DataOutputStream, options: StreamOptions) {
        val rate = options.sampleRate
        val audioSamples = rate / 50
        val source = when (options.audioMode) {
            1 -> MediaRecorder.AudioSource.VOICE_COMMUNICATION
            2 -> if (context.getSystemService(AudioManager::class.java)
                    .getProperty(AudioManager.PROPERTY_SUPPORT_AUDIO_SOURCE_UNPROCESSED) == "true") {
                MediaRecorder.AudioSource.UNPROCESSED
            } else {
                MediaRecorder.AudioSource.VOICE_RECOGNITION
            }
            else -> MediaRecorder.AudioSource.MIC
        }
        val mask = if (options.channels == 2) AudioFormat.CHANNEL_IN_STEREO else AudioFormat.CHANNEL_IN_MONO
        val encoding = if (options.floatAudio) AudioFormat.ENCODING_PCM_FLOAT else AudioFormat.ENCODING_PCM_16BIT
        val countPerPacket = audioSamples * options.channels
        val bytesPerPacket = countPerPacket * if (options.floatAudio) 4 else 2
        val minimum = AudioRecord.getMinBufferSize(rate, mask, encoding)
        val unsupported = "このマイク形式を使用できません。Windowsでモノラル・16ビットなどに切り替えてください。"
        if (minimum <= 0) throw IOException(unsupported)
        val record = try {
            AudioRecord.Builder().setAudioSource(source)
                .setAudioFormat(AudioFormat.Builder().setSampleRate(rate).setChannelMask(mask).setEncoding(encoding).build())
                .setBufferSizeInBytes(maxOf(minimum, bytesPerPacket * 4))
                .build()
        } catch (failure: IllegalArgumentException) {
            throw IOException(unsupported, failure)
        } catch (failure: UnsupportedOperationException) {
            throw IOException(unsupported, failure)
        }
        var recording = false
        try {
            if (record.state != AudioRecord.STATE_INITIALIZED || record.channelCount != options.channels) {
                throw IOException(unsupported)
            }
            record.startRecording()
            recording = true
            val floats = if (options.floatAudio) FloatArray(countPerPacket) else null
            val shorts = if (options.floatAudio) null else ShortArray(countPerPacket)
            val data = ByteArray(bytesPerPacket)
            val encoded = ByteBuffer.wrap(data).order(ByteOrder.LITTLE_ENDIAN)
            val timestamp = AudioTimestamp()
            var frame = 0L
            var originNs: Long? = null
            var sequence = 0
            while (!closed.get()) {
                var filled = 0
                while (filled < countPerPacket && !closed.get()) {
                    val count = if (floats != null) {
                        record.read(floats, filled, countPerPacket - filled, AudioRecord.READ_BLOCKING)
                    } else {
                        record.read(checkNotNull(shorts), filled, countPerPacket - filled, AudioRecord.READ_BLOCKING)
                    }
                    if (count < 0) throw IOException("マイクから音声を取得できません。")
                    filled += count
                }
                if (closed.get()) break
                if (record.getTimestamp(timestamp, AudioTimestamp.TIMEBASE_MONOTONIC) == AudioRecord.SUCCESS) {
                    originNs = timestamp.nanoTime - timestamp.framePosition * 1_000_000_000L / rate
                }
                val origin = originNs ?: (System.nanoTime() - (frame + audioSamples) * 1_000_000_000L / rate)
                originNs = origin
                val captureNs = origin + frame * 1_000_000_000L / rate
                encoded.clear()
                if (floats != null) floats.forEach(encoded::putFloat)
                else checkNotNull(shorts).forEach(encoded::putShort)
                packet(output, 2, sequence++, captureNs / 1_000L, data)
                frame += audioSamples
            }
        } finally {
            if (recording) runCatching { record.stop() }
            record.release()
        }
    }

    private fun captureVideo(
        output: DataOutputStream, manager: CameraManager, options: StreamOptions,
        cameras: Map<Int, CameraSpec>, requested: AtomicInteger, extended: Boolean, followDisplay: Boolean
    ) {
        val initialRotation = displayRotation()
        var sequence = 0
        var active: Int? = null
        fun event(kind: Int, data: ByteArray) {
            if (extended) packet(output, kind, sequence++, System.nanoTime() / 1000, data)
        }
        while (!closed.get()) {
            val target = requested.get()
            try {
                val spec = cameras[target] ?: throw IOException("このカメラは現在の解像度・フレームレートで使用できません。")
                val legacyRotation = spec.clockwiseRotation(initialRotation).let {
                    if (it % 180 == 0) it else spec.clockwiseRotation(Surface.ROTATION_90)
                }
                captureLens(manager, spec, target, options, cameras, requested, onRejected = { unavailable ->
                    event(5, byteArrayOf(unavailable.toByte()))
                }) { first, timestamp, bytes ->
                    if (first) {
                        active = target
                        event(4, byteArrayOf(target.toByte()))
                    }
                    val rotation = if (followDisplay) spec.clockwiseRotation(displayRotation()) else legacyRotation
                    val kind = when (rotation) {
                        180 -> 3
                        90 -> if (followDisplay) 7 else 1
                        270 -> if (followDisplay) 8 else 1
                        else -> 1
                    }
                    packet(output, kind, sequence++, timestamp, bytes)
                }
            } catch (failure: Exception) {
                if (closed.get()) return
                val previous = active
                if (previous != null && previous != target) {
                    requested.compareAndSet(target, previous)
                    event(5, byteArrayOf(target.toByte()))
                    continue
                }
                event(6, (failure.cause?.message ?: failure.message ?: "カメラを開始できません。")
                    .take(160).toByteArray(Charsets.UTF_8))
                throw failure
            }
        }
    }

    @SuppressLint("MissingPermission")
    private fun captureLens(
        manager: CameraManager,
        spec: CameraSpec,
        target: Int,
        options: StreamOptions,
        cameras: Map<Int, CameraSpec>,
        requested: AtomicInteger,
        onRejected: (Int) -> Unit,
        onFrame: (Boolean, Long, ByteArray) -> Unit
    ) {
        val codec = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_VIDEO_AVC)
        val cameraThread = HandlerThread("usb-camera-capture").apply { start() }
        val handler = Handler(cameraThread.looper)
        var input: Surface? = null
        var device: CameraDevice? = null
        var capture: CameraCaptureSession? = null
        var started = false
        try {
            val format = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, options.width, options.height).apply {
                setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface)
                setInteger(MediaFormat.KEY_PROFILE, MediaCodecInfo.CodecProfileLevel.AVCProfileBaseline)
                setInteger(MediaFormat.KEY_BIT_RATE, options.bitrate)
                setInteger(MediaFormat.KEY_FRAME_RATE, options.fps)
                setFloat(MediaFormat.KEY_MAX_FPS_TO_ENCODER, options.fps.toFloat())
                setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1)
                setInteger(MediaFormat.KEY_MAX_B_FRAMES, 0)
            }
            codec.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
            val surface = codec.createInputSurface()
            input = surface
            codec.start()
            started = true

            val opened = CompletableFuture<CameraDevice>()
            val fault = AtomicReference<IOException?>()
            val cameraClosed = CompletableFuture<Unit>()
            manager.openCamera(spec.id, object : CameraDevice.StateCallback() {
                override fun onOpened(camera: CameraDevice) {
                    if (closed.get() || !opened.complete(camera)) camera.close()
                }

                override fun onClosed(camera: CameraDevice) {
                    cameraClosed.complete(Unit)
                }

                override fun onDisconnected(camera: CameraDevice) {
                    camera.close()
                    val failure = IOException("カメラが切断されました。")
                    if (!opened.completeExceptionally(failure)) fault.set(failure)
                }

                override fun onError(camera: CameraDevice, error: Int) {
                    camera.close()
                    val failure = IOException("カメラを開けません ($error)。")
                    if (!opened.completeExceptionally(failure)) fault.set(failure)
                }
            }, handler)
            val camera = try {
                opened.get(2, TimeUnit.SECONDS)
            } catch (exception: Exception) {
                if (!opened.cancel(false)) runCatching { opened.getNow(null)?.close() }
                throw exception
            }
            device = camera
            if (closed.get()) return

            val configured = CompletableFuture<CameraCaptureSession>()
            val configuration = OutputConfiguration(surface).apply {
                spec.physicalId?.let { setPhysicalCameraId(it) }
                if (Build.VERSION.SDK_INT >= 33) timestampBase = OutputConfiguration.TIMESTAMP_BASE_MONOTONIC
            }
            val request = camera.createCaptureRequest(CameraDevice.TEMPLATE_RECORD).apply {
                addTarget(surface)
                set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, spec.fps)
            }.build()
            camera.createCaptureSession(SessionConfiguration(
                SessionConfiguration.SESSION_REGULAR, listOf(configuration), { handler.post(it) },
                object : CameraCaptureSession.StateCallback() {
                    override fun onConfigured(session: CameraCaptureSession) {
                        if (closed.get() || !configured.complete(session)) session.close()
                    }
                    override fun onConfigureFailed(session: CameraCaptureSession) {
                        configured.completeExceptionally(IOException("指定した画質で撮影を開始できません。"))
                    }
                }
            ))
            capture = try {
                configured.get(2, TimeUnit.SECONDS)
            } catch (exception: Exception) {
                if (!configured.cancel(false)) runCatching { configured.getNow(null)?.close() }
                throw exception
            }
            capture.setRepeatingRequest(request, null, handler)

            val info = MediaCodec.BufferInfo()
            var config = ByteArray(0)
            var first = true
            val firstFrameDeadline = SystemClock.elapsedRealtime() + 1_800
            while (!closed.get()) {
                fault.get()?.let { throw it }
                if (first && SystemClock.elapsedRealtime() >= firstFrameDeadline) {
                    throw IOException("選択したカメラから映像を受信できません。")
                }
                val desired = requested.get()
                if (desired != target) {
                    if (desired in cameras) {
                        capture?.close()
                        capture = null
                        camera.close()
                        device = null
                        runCatching { cameraClosed.get(550, TimeUnit.MILLISECONDS) }
                        return
                    }
                    if (requested.compareAndSet(desired, target)) onRejected(desired)
                }
                val index = codec.dequeueOutputBuffer(info, 25_000)
                if (index == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                    val actual = codec.outputFormat
                    config = listOfNotNull(actual.getByteBuffer("csd-0"), actual.getByteBuffer("csd-1"))
                        .fold(ByteArray(0)) { result, buffer -> result + annexB(bytes(buffer)) }
                }
                if (index < 0) continue
                val encoded = try {
                    val buffer = codec.getOutputBuffer(index) ?: throw IOException("映像を取得できません。")
                    buffer.position(info.offset)
                    buffer.limit(info.offset + info.size)
                    annexB(bytes(buffer))
                } finally {
                    codec.releaseOutputBuffer(index, false)
                }
                if (info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG != 0) {
                    if (encoded.isNotEmpty()) config = encoded
                    continue
                }
                if (encoded.isEmpty()) continue
                val keyframe = info.flags and MediaCodec.BUFFER_FLAG_KEY_FRAME != 0
                if (first && !keyframe) continue
                val payload = if (keyframe) config + encoded else encoded
                if (payload.size > MAX_VIDEO) throw IOException("映像フレームが大きすぎます。")
                onFrame(first, info.presentationTimeUs, payload)
                first = false
            }
        } finally {
            capture?.close()
            device?.close()
            if (started) runCatching { codec.stop() }
            input?.release()
            codec.release()
            cameraThread.quitSafely()
        }
    }

    private fun bytes(buffer: ByteBuffer): ByteArray = ByteArray(buffer.remaining()).also { buffer.duplicate().get(it) }

    // The Windows decoder uses Annex B. Some encoders return length-prefixed access units.
    private fun annexB(data: ByteArray): ByteArray {
        if (data.isEmpty()) return data
        if (data.size >= 4 && data[0] == 0.toByte() && data[1] == 0.toByte() &&
            (data[2] == 1.toByte() || (data[2] == 0.toByte() && data[3] == 1.toByte()))) return data
        val result = data.copyOf()
        val reader = ByteBuffer.wrap(data)
        while (reader.remaining() >= 4) {
            val start = reader.position()
            val length = reader.int
            if (length <= 0 || length > reader.remaining()) throw IOException("未知のH.264形式です。")
            result[start] = 0
            result[start + 1] = 0
            result[start + 2] = 0
            result[start + 3] = 1
            reader.position(reader.position() + length)
        }
        if (reader.hasRemaining()) throw IOException("H.264データが途中で途切れています。")
        return result
    }

    private fun packet(output: DataOutputStream, kind: Int, sequence: Int, timestamp: Long, data: ByteArray) {
        output.writeInt(MAGIC)
        output.writeInt(kind)
        output.writeInt(data.size)
        output.writeInt(sequence)
        output.writeLong(timestamp)
        output.write(data)
        output.flush()
    }

    private fun finish(message: String) {
        if (releaseConnections()) status(this, message, true)
    }

    override fun close() {
        releaseConnections()
    }

    private fun releaseConnections(): Boolean {
        if (!closed.compareAndSet(false, true)) return false
        approval.complete(false)
        synchronized(connections) {
            connections.forEach { runCatching { it.close() } }
            connections.clear()
        }
        return true
    }
}
