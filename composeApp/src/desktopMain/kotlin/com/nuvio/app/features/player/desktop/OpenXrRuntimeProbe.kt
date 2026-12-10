package com.nuvio.app.features.player.desktop

internal sealed interface OpenXrRuntimeStatus {
    data class Available(val runtimeName: String) : OpenXrRuntimeStatus
    data class Unavailable(val reason: String) : OpenXrRuntimeStatus
}

/**
 * Queries the optional native OpenXR probe without affecting normal playback.
 * A runtime is considered usable only when the OpenXR loader can create an instance.
 */
internal object OpenXrRuntimeProbe {
    private val status: OpenXrRuntimeStatus by lazy(LazyThreadSafetyMode.PUBLICATION) {
        if (DesktopHostOs.current != DesktopHostOs.LINUX) {
            OpenXrRuntimeStatus.Unavailable("OpenXR probing is currently available on Linux only.")
        } else {
            runCatching {
                System.loadLibrary("nuvio_openxr_probe")
                val raw = nativeRuntimeStatus()
                if (raw.startsWith("available:")) {
                    OpenXrRuntimeStatus.Available(raw.removePrefix("available:").ifBlank { "OpenXR runtime" })
                } else {
                    OpenXrRuntimeStatus.Unavailable(raw.removePrefix("unavailable:").ifBlank { "No active OpenXR runtime." })
                }
            }.getOrElse { error ->
                OpenXrRuntimeStatus.Unavailable(error.message ?: error.javaClass.simpleName)
            }
        }
    }

    fun current(): OpenXrRuntimeStatus = status

    @JvmStatic
    private external fun nativeRuntimeStatus(): String
}
