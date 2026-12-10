package com.nuvio.app.features.player

import kotlin.test.Test
import kotlin.test.assertEquals

class VrTextureMappingTest {
    @Test
    fun mapsMonoToTheWholeTextureForBothEyes() {
        val layout = VrVideoLayout(VrProjection.EQUIRECTANGULAR_360, VrStereo.MONO)
        assertEquals(VrTextureRegion(0f, 0f, 1f, 1f), layout.textureRegion(VrEye.LEFT))
        assertEquals(VrTextureRegion(0f, 0f, 1f, 1f), layout.textureRegion(VrEye.RIGHT))
    }

    @Test
    fun mapsSideBySideEyesInDisplayOrder() {
        val layout = VrVideoLayout(VrProjection.EQUIRECTANGULAR_180, VrStereo.SIDE_BY_SIDE)
        assertEquals(VrTextureRegion(0f, 0f, 0.5f, 1f), layout.textureRegion(VrEye.LEFT))
        assertEquals(VrTextureRegion(0.5f, 0f, 0.5f, 1f), layout.textureRegion(VrEye.RIGHT))
    }

    @Test
    fun reversesSideBySideEyes() {
        val layout = VrVideoLayout(VrProjection.EQUIRECTANGULAR_180, VrStereo.SIDE_BY_SIDE_REVERSED)
        assertEquals(VrTextureRegion(0.5f, 0f, 0.5f, 1f), layout.textureRegion(VrEye.LEFT))
        assertEquals(VrTextureRegion(0f, 0f, 0.5f, 1f), layout.textureRegion(VrEye.RIGHT))
    }

    @Test
    fun mapsTopBottomEyesInDisplayOrder() {
        val layout = VrVideoLayout(VrProjection.EQUIRECTANGULAR_180, VrStereo.TOP_BOTTOM)
        assertEquals(VrTextureRegion(0f, 0f, 1f, 0.5f), layout.textureRegion(VrEye.LEFT))
        assertEquals(VrTextureRegion(0f, 0.5f, 1f, 0.5f), layout.textureRegion(VrEye.RIGHT))
    }

    @Test
    fun reversesTopBottomEyes() {
        val layout = VrVideoLayout(VrProjection.EQUIRECTANGULAR_180, VrStereo.TOP_BOTTOM_REVERSED)
        assertEquals(VrTextureRegion(0f, 0.5f, 1f, 0.5f), layout.textureRegion(VrEye.LEFT))
        assertEquals(VrTextureRegion(0f, 0f, 1f, 0.5f), layout.textureRegion(VrEye.RIGHT))
    }

    @Test
    fun mapsNormalizedCoordinatesInsideTheEyeRegion() {
        val region = VrTextureRegion(0.5f, 0f, 0.5f, 1f)
        assertEquals(0.5f to 0f, region.map(0f, 0f))
        assertEquals(1f to 1f, region.map(1f, 1f))
    }
}
