package com.nuvio.app.features.player

/**
 * Keeps playback from remaining paused after the engine reaches ready without a user pause.
 *
 * This is intentionally engine-agnostic so native libmpv and other playback engines can share the
 * same recovery decision without importing an Android-TV player stack.
 */
internal object PlayerFirstFrameWatchdogPolicy {

    enum class RecoveryAction {
        None,
        ForcePlayWhenReady,
    }

    data class Input(
        val hasRenderedFirstFrame: Boolean,
        val currentStreamHasVideoTrack: Boolean,
        val isReady: Boolean,
        val playWhenReady: Boolean,
        val userPausedManually: Boolean,
        val isForeground: Boolean = true,
    )

    fun evaluate(input: Input): RecoveryAction {
        if (!input.isForeground ||
            input.hasRenderedFirstFrame ||
            !input.currentStreamHasVideoTrack ||
            !input.isReady ||
            input.playWhenReady ||
            input.userPausedManually
        ) {
            return RecoveryAction.None
        }
        return RecoveryAction.ForcePlayWhenReady
    }
}
