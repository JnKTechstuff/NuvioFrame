package com.nuvio.app.features.player

/**
 * The eye that receives a view from an OpenXR stereo session.
 */
enum class VrEye {
    LEFT,
    RIGHT,
}

/**
 * Normalized sampling rectangle for one eye inside the decoded video texture.
 *
 * The coordinates use the conventional top-left video origin:
 * (0, 0) is the top-left of the decoded frame and (1, 1) is the bottom-right.
 */
data class VrTextureRegion(
    val uOffset: Float,
    val vOffset: Float,
    val uScale: Float,
    val vScale: Float,
) {
    init {
        require(uOffset in 0f..1f)
        require(vOffset in 0f..1f)
        require(uScale > 0f && uScale <= 1f)
        require(vScale > 0f && vScale <= 1f)
        require(uOffset + uScale <= 1f)
        require(vOffset + vScale <= 1f)
    }

    fun map(u: Float, v: Float): Pair<Float, Float> =
        (uOffset + u * uScale) to (vOffset + v * vScale)
}

/** Normalized video texture coordinate for a ray in projection-local space. */
data class VrTextureCoordinate(val u: Float, val v: Float)

/**
 * Maps a normalized direction to the source video texture. The direction uses
 * +Z as forward, +X as right and +Y as up. Equirectangular content spans the
 * full longitude for 360° or the forward hemisphere for 180°.
 */
fun VrVideoLayout.sampleCoordinate(eye: VrEye, direction: VrDirection): VrTextureCoordinate {
    val length = kotlin.math.sqrt(
        direction.x * direction.x + direction.y * direction.y + direction.z * direction.z,
    )
    require(length > 0f && length.isFinite())
    val x = direction.x / length
    val y = direction.y / length
    val z = direction.z / length
    val normalized = when (projection) {
        VrProjection.EQUIRECTANGULAR_180, VrProjection.EQUIRECTANGULAR_360 -> {
            val longitude = kotlin.math.atan2(x, z)
            val latitude = kotlin.math.asin(y.coerceIn(-1f, 1f))
            val horizontalSpan = if (projection == VrProjection.EQUIRECTANGULAR_180) {
                kotlin.math.PI.toFloat()
            } else {
                (2.0 * kotlin.math.PI).toFloat()
            }
            (longitude / horizontalSpan + 0.5f) to (0.5f - latitude / kotlin.math.PI.toFloat())
        }
        VrProjection.FISHEYE -> {
            val theta = kotlin.math.acos(z.coerceIn(-1f, 1f))
            val radialScale = if (theta == 0f) 0f else theta / (kotlin.math.PI.toFloat() / 2f)
            val radialLength = radialScale.coerceAtMost(1f)
            val azimuth = kotlin.math.atan2(y, x)
            (0.5f + radialLength * kotlin.math.cos(azimuth) * 0.5f) to
                (0.5f - radialLength * kotlin.math.sin(azimuth) * 0.5f)
        }
    }
    val normalizedLongitude = normalized.first.coerceIn(0f, 1f)
    val normalizedLatitude = normalized.second.coerceIn(0f, 1f)
    val region = textureRegion(eye)
    val (u, v) = region.map(normalizedLongitude, normalizedLatitude)
    return VrTextureCoordinate(u, v)
}

data class VrDirection(val x: Float, val y: Float, val z: Float)

/**
 * Texture mapping used by the native OpenXR renderer for a detected VR layout.
 *
 * This remains platform-neutral so the native renderer can consume the same mapping
 * as the metadata/UI layer without pulling an Android-TV player stack into the build.
 */
fun VrVideoLayout.textureRegion(eye: VrEye): VrTextureRegion {
    val left = eye == VrEye.LEFT
    return when (stereo) {
        VrStereo.MONO -> VrTextureRegion(0f, 0f, 1f, 1f)
        VrStereo.SIDE_BY_SIDE ->
            if (left) VrTextureRegion(0f, 0f, 0.5f, 1f)
            else VrTextureRegion(0.5f, 0f, 0.5f, 1f)
        VrStereo.SIDE_BY_SIDE_REVERSED ->
            if (left) VrTextureRegion(0.5f, 0f, 0.5f, 1f)
            else VrTextureRegion(0f, 0f, 0.5f, 1f)
        VrStereo.TOP_BOTTOM ->
            if (left) VrTextureRegion(0f, 0f, 1f, 0.5f)
            else VrTextureRegion(0f, 0.5f, 1f, 0.5f)
        VrStereo.TOP_BOTTOM_REVERSED ->
            if (left) VrTextureRegion(0f, 0.5f, 1f, 0.5f)
            else VrTextureRegion(0f, 0f, 1f, 0.5f)
    }
}
