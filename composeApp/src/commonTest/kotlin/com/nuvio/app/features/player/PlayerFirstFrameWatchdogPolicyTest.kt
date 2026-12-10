package com.nuvio.app.features.player

import kotlin.test.Test
import kotlin.test.assertEquals

class PlayerFirstFrameWatchdogPolicyTest {

    @Test
    fun forcesPlayWhenReadyIfReadyVideoHasNotStarted() {
        assertEquals(
            PlayerFirstFrameWatchdogPolicy.RecoveryAction.ForcePlayWhenReady,
            PlayerFirstFrameWatchdogPolicy.evaluate(
                PlayerFirstFrameWatchdogPolicy.Input(
                    hasRenderedFirstFrame = false,
                    currentStreamHasVideoTrack = true,
                    isReady = true,
                    playWhenReady = false,
                    userPausedManually = false,
                ),
            ),
        )
    }

    @Test
    fun doesNotOverrideManualPause() {
        assertEquals(
            PlayerFirstFrameWatchdogPolicy.RecoveryAction.None,
            PlayerFirstFrameWatchdogPolicy.evaluate(
                PlayerFirstFrameWatchdogPolicy.Input(
                    hasRenderedFirstFrame = false,
                    currentStreamHasVideoTrack = true,
                    isReady = true,
                    playWhenReady = false,
                    userPausedManually = true,
                ),
            ),
        )
    }

    @Test
    fun doesNotForceBeforeFirstFrameIsReady() {
        assertEquals(
            PlayerFirstFrameWatchdogPolicy.RecoveryAction.None,
            PlayerFirstFrameWatchdogPolicy.evaluate(
                PlayerFirstFrameWatchdogPolicy.Input(
                    hasRenderedFirstFrame = false,
                    currentStreamHasVideoTrack = true,
                    isReady = false,
                    playWhenReady = false,
                    userPausedManually = false,
                ),
            ),
        )
    }

    @Test
    fun doesNotForceAudioOnlyOrBackgroundPlayback() {
        assertEquals(
            PlayerFirstFrameWatchdogPolicy.RecoveryAction.None,
            PlayerFirstFrameWatchdogPolicy.evaluate(
                PlayerFirstFrameWatchdogPolicy.Input(
                    hasRenderedFirstFrame = false,
                    currentStreamHasVideoTrack = false,
                    isReady = true,
                    playWhenReady = false,
                    userPausedManually = false,
                ),
            ),
        )
        assertEquals(
            PlayerFirstFrameWatchdogPolicy.RecoveryAction.None,
            PlayerFirstFrameWatchdogPolicy.evaluate(
                PlayerFirstFrameWatchdogPolicy.Input(
                    hasRenderedFirstFrame = false,
                    currentStreamHasVideoTrack = true,
                    isReady = true,
                    playWhenReady = false,
                    userPausedManually = false,
                    isForeground = false,
                ),
            ),
        )
    }
}
