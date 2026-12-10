package com.nuvio.app.features.player

internal object PlaybackStallWatchdogPolicy {
    const val SAMPLE_INTERVAL_MS = 1_000L
    const val STALL_THRESHOLD_MS = 8_000L
    const val MAX_BUFFER_WAIT_MS = 60_000L
    const val MIN_BUFFER_AHEAD_MS = 1_500L
    const val SKIP_PAST_BUFFER_MS = 250L

    data class Sample(
        val positionMs: Long,
        val bufferedPositionMs: Long,
        val durationMs: Long,
        val isPlaying: Boolean,
        val isLoading: Boolean,
        val isEnded: Boolean,
        val shouldPlay: Boolean,
        val initialSeekApplied: Boolean,
        val isScrubbing: Boolean,
        val isForeground: Boolean,
        val hasError: Boolean,
    )

    sealed interface Decision {
        data object Reset : Decision
        data object Wait : Decision
        data class SeekTo(val positionMs: Long) : Decision
    }

    fun evaluate(sample: Sample, stalledForMs: Long): Decision {
        if (!sample.isForeground || !sample.shouldPlay || !sample.isPlaying ||
            sample.isLoading || sample.isEnded || !sample.initialSeekApplied ||
            sample.isScrubbing || sample.hasError || sample.durationMs <= 0L ||
            sample.positionMs < 0L
        ) return Decision.Reset

        if (stalledForMs < STALL_THRESHOLD_MS) return Decision.Wait
        val bufferedAheadMs = (sample.bufferedPositionMs - sample.positionMs).coerceAtLeast(0L)
        if (bufferedAheadMs >= MIN_BUFFER_AHEAD_MS && stalledForMs < MAX_BUFFER_WAIT_MS) {
            return Decision.Wait
        }

        val bufferedEdgeMs = sample.bufferedPositionMs.coerceAtLeast(sample.positionMs)
        val target = if (bufferedEdgeMs > Long.MAX_VALUE - SKIP_PAST_BUFFER_MS) {
            Long.MAX_VALUE
        } else {
            bufferedEdgeMs + SKIP_PAST_BUFFER_MS
        }.coerceAtMost((sample.durationMs - 1L).coerceAtLeast(0L))
        return if (target > sample.positionMs) Decision.SeekTo(target) else Decision.Reset
    }
}
