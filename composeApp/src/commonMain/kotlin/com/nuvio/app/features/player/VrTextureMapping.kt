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
