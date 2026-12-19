package local.usbcamera.sender

import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraManager
import android.media.MediaCodec
import android.util.Range
import android.util.Size
import android.view.Surface
import kotlin.math.abs
import kotlin.math.hypot

internal data class CameraSpec(
    val id: String,
    val physicalId: String?,
    val fps: Range<Int>,
    val sensorOrientation: Int,
    val frontFacing: Boolean
) {
    fun clockwiseRotation(displayRotation: Int): Int {
        val displayDegrees = when (displayRotation) {
            Surface.ROTATION_90 -> 90
            Surface.ROTATION_180 -> 180
            Surface.ROTATION_270 -> 270
            else -> 0
        }
        val offset = if (frontFacing) displayDegrees else -displayDegrees
        return (sensorOrientation + offset + 360) % 360
    }
}

internal fun cameraCatalog(manager: CameraManager, options: StreamOptions): Map<Int, CameraSpec> {
    val characteristics = manager.cameraIdList.mapNotNull { id ->
        runCatching { id to manager.getCameraCharacteristics(id) }.getOrNull()
    }.toMap()
    val available = mutableMapOf<Int, CameraSpec>()
    val front = characteristics.entries.firstOrNull { it.value.facing() == CameraCharacteristics.LENS_FACING_FRONT }
    val back = characteristics.entries.firstOrNull { it.value.facing() == CameraCharacteristics.LENS_FACING_BACK }
    front?.let { cameraSpec(it.key, null, it.value, it.value, options) }
        ?.let { available[CAMERA_FRONT] = it }
    if (back == null) return available
    cameraSpec(back.key, null, back.value, back.value, options)
        ?.let { available[CAMERA_BACK] = it }
    val reference = back.value.relativeFocalLength() ?: return available

    val candidates = characteristics.flatMap { (id, opened) ->
        if (opened.facing() != CameraCharacteristics.LENS_FACING_BACK) return@flatMap emptyList()
        val physical = opened.physicalCameraIds.sorted().mapNotNull { physicalId ->
            // Public camera IDs can be opened directly without a physical output stream.
            if (physicalId in characteristics) return@mapNotNull null
            val sensor = runCatching { manager.getCameraCharacteristics(physicalId) }.getOrNull()
                ?: return@mapNotNull null
            if (sensor.facing() != CameraCharacteristics.LENS_FACING_BACK) return@mapNotNull null
            lensCandidate(id, physicalId, sensor, opened, options)
        }
        if (opened.physicalCameraIds.isEmpty()) {
            listOfNotNull(lensCandidate(id, null, opened, opened, options))
        } else physical
    }
    candidates.filter { it.relative / reference in 0.80..1.25 }
        .minByOrNull { abs(it.relative / reference - 1) }?.let { available[CAMERA_WIDE] = it.spec }
    candidates.filter { it.relative / reference < 0.80 }
        .minByOrNull { it.relative }?.let { available[CAMERA_ULTRAWIDE] = it.spec }
    candidates.filter { it.relative / reference > 1.25 }
        .maxByOrNull { it.relative }?.let { available[CAMERA_TELEPHOTO] = it.spec }
    return available
}

private data class LensCandidate(val relative: Double, val spec: CameraSpec)

private fun lensCandidate(
    id: String, physicalId: String?, sensor: CameraCharacteristics, opened: CameraCharacteristics,
    options: StreamOptions
): LensCandidate? {
    val focal = sensor.relativeFocalLength() ?: return null
    val spec = cameraSpec(id, physicalId, sensor, opened, options) ?: return null
    return LensCandidate(focal, spec)
}

private fun CameraCharacteristics.facing() = get(CameraCharacteristics.LENS_FACING)

private fun CameraCharacteristics.relativeFocalLength(): Double? {
    val size = get(CameraCharacteristics.SENSOR_INFO_PHYSICAL_SIZE) ?: return null
    val focal = get(CameraCharacteristics.LENS_INFO_AVAILABLE_FOCAL_LENGTHS)?.firstOrNull() ?: return null
    val diagonal = hypot(size.width.toDouble(), size.height.toDouble())
    return (focal / diagonal).takeIf { it.isFinite() && it > 0 }
}

private fun cameraSpec(
    id: String, physicalId: String?, sensor: CameraCharacteristics, opened: CameraCharacteristics,
    options: StreamOptions
): CameraSpec? {
    val map = sensor.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP)
        ?: opened.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP)
    val sizes = map?.getOutputSizes(MediaCodec::class.java).orEmpty()
    val rates = opened.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES).orEmpty()
    val rate = rates.filter { it.upper == options.fps }.maxByOrNull { it.lower }
        ?: if (options.fps < 30) rates.filter { it.upper == 30 }.maxByOrNull { it.lower } else null
    if (Size(options.width, options.height) !in sizes || rate == null) return null
    val orientation = sensor.get(CameraCharacteristics.SENSOR_ORIENTATION)
        ?: opened.get(CameraCharacteristics.SENSOR_ORIENTATION) ?: 0
    return CameraSpec(id, physicalId, rate, orientation, sensor.facing() == CameraCharacteristics.LENS_FACING_FRONT)
}
