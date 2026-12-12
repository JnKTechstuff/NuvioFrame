package com.nuvio.app.features.player

import kotlin.test.Test
import kotlin.test.assertEquals
import kotlin.test.assertNull

class VrVideoLayoutTest {
    @Test
    fun detectsVr180SideBySide() {
        assertEquals(
            VrVideoLayout(VrProjection.EQUIRECTANGULAR_180, VrStereo.SIDE_BY_SIDE),
            detectVrVideoLayout("Show.S01E01.VR180.SBS.mp4"),
        )
    }

    @Test
    fun detectsVr360Mono() {
        assertEquals(
            VrVideoLayout(VrProjection.EQUIRECTANGULAR_360, VrStereo.MONO),
            detectVrVideoLayout("travel_360.mp4"),
        )
    }

    @Test
    fun detectsReversedTopBottom() {
        assertEquals(
            VrVideoLayout(VrProjection.EQUIRECTANGULAR_180, VrStereo.TOP_BOTTOM_REVERSED),
            detectVrVideoLayout("VR180_BT.mkv"),
        )
    }

    @Test
    fun detectsFisheye() {
        assertEquals(
            VrVideoLayout(VrProjection.FISHEYE, VrStereo.MONO),
            detectVrVideoLayout("concert_fisheye190.webm"),
        )
    }

    @Test
    fun doesNotClassifyOrdinaryFlatVideo() {
        assertNull(detectVrVideoLayout("movie_360p.mp4", width = 640, height = 360))
    }

    @Test
    fun usesAspectRatioOnlyWithStereoMarkers() {
        assertEquals(
            VrVideoLayout(VrProjection.EQUIRECTANGULAR_180, VrStereo.SIDE_BY_SIDE),
            detectVrVideoLayout("camera_SBS.mkv", width = 3840, height = 1920),
        )
    }
}
