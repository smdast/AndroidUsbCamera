package local.usbcamera.sender

import android.hardware.camera2.CameraCharacteristics
import java.io.DataInputStream
import java.io.IOException

internal data class StreamOptions(
    val width: Int = 1280,
    val height: Int = 720,
    val fps: Int = 30,
    val bitrate: Int = 3_000_000,
    val sampleRate: Int = 48_000,
    val audioMode: Int = 0,
    val camera: Int = 0,
    val channels: Int = 1,
    val floatAudio: Boolean = false,
    val microphone: Boolean = true
) {
    companion object {
        fun read(input: DataInputStream, highQuality: Boolean, rearLenses: Boolean, optionalAudio: Boolean = false): StreamOptions {
            val size = input.readUnsignedByte()
            val fps = input.readUnsignedByte()
            val mbps = input.readUnsignedByte()
            val rate = input.readUnsignedByte()
            val audio = input.readUnsignedByte()
            val camera = input.readUnsignedByte()
            val channels = if (highQuality) input.readUnsignedByte() else 1
            val encoding = if (highQuality) input.readUnsignedByte() else 0
            val sizes = if (highQuality) 0..2 else 0..1
            if (size !in sizes || fps !in listOf(15, 30) || mbps !in listOf(1, 2, 3, 5, 8, 12, 16) ||
                rate !in listOf(16, 24, 48) || audio !in 0..2 || camera !in 0..(if (rearLenses) 5 else 2) ||
                channels !in 1..2 || encoding !in 0..(if (optionalAudio) 3 else 1)
            ) throw IOException("Windowsから受信した配信設定を使用できません。")
            return StreamOptions(
                listOf(640, 1280, 1920)[size], listOf(480, 720, 1080)[size],
                fps, mbps * 1_000_000, rate * 1000, audio, camera, channels, encoding % 2 == 1, encoding < 2
            )
        }
    }
}

internal const val CAMERA_PHONE = 0
internal const val CAMERA_FRONT = 1
internal const val CAMERA_BACK = 2
internal const val CAMERA_WIDE = 3
internal const val CAMERA_ULTRAWIDE = 4
internal const val CAMERA_TELEPHOTO = 5

internal fun cameraCode(lens: Int): Int =
    if (lens == CameraCharacteristics.LENS_FACING_FRONT) CAMERA_FRONT else CAMERA_BACK
