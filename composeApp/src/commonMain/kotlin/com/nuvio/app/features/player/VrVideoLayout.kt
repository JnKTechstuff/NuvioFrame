package com.nuvio.app.features.player

/**
 * How a video should be projected inside an immersive player.
 *
 * The Steam Frame Linux ARM64 OpenXR renderer consumes this model.
 */
enum class VrProjection(val label: String) {
    EQUIRECTANGULAR_180("VR180"),
    EQUIRECTANGULAR_360("VR360"),
    FISHEYE("Fisheye"),
}

enum class VrStereo(val label: String) {
    MONO("Mono"),
    SIDE_BY_SIDE("Side-by-side"),
    SIDE_BY_SIDE_REVERSED("Side-by-side (reversed)"),
    TOP_BOTTOM("Top-bottom"),
    TOP_BOTTOM_REVERSED("Top-bottom (reversed)"),
}

data class VrVideoLayout(
    val projection: VrProjection,
    val stereo: VrStereo = VrStereo.MONO,
)

/** User-adjustable placement for Nuvio's virtual cinema screen, in metres. */
data class VrCinemaPlacement(
    val distanceMeters: Float = 3.0f,
    val widthMeters: Float = 2.4f,
    val verticalOffsetMeters: Float = 0.0f,
    val yawRadians: Float = 0.0f,
) {
    init {
        require(distanceMeters in 0.5f..12.0f)
        require(widthMeters in 0.5f..8.0f)
        require(verticalOffsetMeters in -2.0f..2.0f)
        require(yawRadians in -kotlin.math.PI.toFloat()..kotlin.math.PI.toFloat())
    }

    val heightMeters: Float get() = widthMeters * 9f / 16f

    /** Screen centre in OpenXR play-space coordinates (Y up, forward is -Z). */
    fun centerPose(): VrPose {
        val halfYaw = yawRadians / 2f
        return VrPose(
            position = VrVector3(
                x = -kotlin.math.sin(yawRadians) * distanceMeters,
                y = verticalOffsetMeters,
                z = -kotlin.math.cos(yawRadians) * distanceMeters,
            ),
            orientation = VrQuaternion(y = kotlin.math.sin(halfYaw), w = kotlin.math.cos(halfYaw)),
        )
    }

    fun moveCloser(stepMeters: Float = 0.15f): VrCinemaPlacement = copy(
        distanceMeters = (distanceMeters - stepMeters).coerceIn(0.5f, 12.0f),
    )

    fun moveFarther(stepMeters: Float = 0.15f): VrCinemaPlacement = copy(
        distanceMeters = (distanceMeters + stepMeters).coerceIn(0.5f, 12.0f),
    )

    fun resize(factor: Float): VrCinemaPlacement {
        require(factor.isFinite() && factor > 0f)
        return copy(widthMeters = (widthMeters * factor).coerceIn(0.5f, 8.0f))
    }

    fun moveVertically(stepMeters: Float): VrCinemaPlacement {
        require(stepMeters.isFinite())
        return copy(verticalOffsetMeters = (verticalOffsetMeters + stepMeters).coerceIn(-2.0f, 2.0f))
    }

    fun rotate(stepRadians: Float): VrCinemaPlacement {
        require(stepRadians.isFinite())
        return copy(yawRadians = (yawRadians + stepRadians).coerceIn(-kotlin.math.PI.toFloat(), kotlin.math.PI.toFloat()))
    }
}

data class VrVector3(val x: Float, val y: Float, val z: Float)

data class VrQuaternion(val x: Float = 0f, val y: Float = 0f, val z: Float = 0f, val w: Float = 1f)

data class VrPose(val position: VrVector3, val orientation: VrQuaternion)

/**
 * Display mode selected from Nuvio's playback bar. Cinema keeps the decoded
 * frame flat and places it as a head-locked-independent OpenXR quad. Immersive
 * mode projects a detected VR layout over the headset's spherical display.
 */
enum class VrPlaybackMode {
    FLAT,
    CINEMA,
    IMMERSIVE,
}

/** Normalized screen aperture used by projection renderers. */
data class VrProjectionAperture(
    val horizontalDegrees: Float,
    val verticalDegrees: Float,
) {
    init {
        require(horizontalDegrees in 1f..360f)
        require(verticalDegrees in 1f..180f)
    }
}

/** Default field of view for the native projection renderer. */
fun VrVideoLayout.projectionAperture(): VrProjectionAperture = when (projection) {
    VrProjection.EQUIRECTANGULAR_180 -> VrProjectionAperture(180f, 180f)
    VrProjection.EQUIRECTANGULAR_360 -> VrProjectionAperture(360f, 180f)
    // Fisheye lens coverage differs between sources; begin with a hemispheric
    // aperture and leave calibration to the per-video placement settings.
    VrProjection.FISHEYE -> VrProjectionAperture(180f, 180f)
}

internal fun detectVrVideoLayout(
    label: String?,
    width: Int? = null,
    height: Int? = null,
): VrVideoLayout? {
    val text = label?.lowercase()?.replace('%', ' ') ?: return null
    if (text.isBlank()) return null

    val hasVrMarker = text.containsToken("vr") || text.contains("virtual reality")
    val projection = when {
        text.contains("fisheye") || text.contains("fish eye") -> VrProjection.FISHEYE
        text.containsToken("180") -> VrProjection.EQUIRECTANGULAR_180
        text.containsToken("360") -> VrProjection.EQUIRECTANGULAR_360
        text.contains("equirect") -> VrProjection.EQUIRECTANGULAR_360
        hasVrMarker -> VrProjection.EQUIRECTANGULAR_180
        width != null && height != null &&
            width >= 2000 &&
            height > 0 &&
            width.toFloat() / height.toFloat() in 1.9f..2.1f &&
            text.containsAnyToken("sbs", "tb", "lr", "ou", "3dh") ->
            VrProjection.EQUIRECTANGULAR_180
        else -> null
    } ?: return null

    val stereo = when {
        text.containsAnyToken("rl", "rightleft", "right-left", "swapeyes", "swapped") ->
            VrStereo.SIDE_BY_SIDE_REVERSED
        text.containsAnyToken("bt", "bottomtop", "bottom-top") ->
            VrStereo.TOP_BOTTOM_REVERSED
        text.containsAnyToken("sbs", "sidebyside", "side-by-side", "lr", "3dh") ->
            VrStereo.SIDE_BY_SIDE
        text.containsAnyToken("tb", "topbottom", "top-bottom", "overunder", "over-under", "ou") ->
            VrStereo.TOP_BOTTOM
        else -> VrStereo.MONO
    }

    return VrVideoLayout(projection, stereo)
}

private fun String.containsToken(token: String): Boolean =
    Regex("(^|[^a-z0-9])${Regex.escape(token)}([^a-z0-9]|$)").containsMatchIn(this)

private fun String.containsAnyToken(vararg tokens: String): Boolean =
    tokens.any { token -> containsToken(token) }
