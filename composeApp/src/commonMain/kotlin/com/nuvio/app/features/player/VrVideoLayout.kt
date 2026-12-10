package com.nuvio.app.features.player

/**
 * How a video should be projected inside an immersive player.
 *
 * This is intentionally platform-neutral. The desktop/OpenXR renderer will consume this model;
 * Android playback stays on its existing path and does not gain an Android-TV player dependency.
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
        text.containsToken("360") || text.contains("equirect") -> VrProjection.EQUIRECTANGULAR_360
        text.containsToken("180") -> VrProjection.EQUIRECTANGULAR_180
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
