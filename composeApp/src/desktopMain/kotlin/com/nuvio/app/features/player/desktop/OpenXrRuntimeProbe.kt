package com.nuvio.app.features.player.desktop

import com.nuvio.app.core.storage.DesktopCache
import java.io.File

internal sealed interface OpenXrRuntimeStatus {
    data class Available(val runtimeName: String) : OpenXrRuntimeStatus
    data class Unavailable(val reason: String) : OpenXrRuntimeStatus
}

internal object OpenXrRuntimeProbe {
    private val status: OpenXrRuntimeStatus by lazy(LazyThreadSafetyMode.PUBLICATION) {
        if (DesktopHostOs.current != DesktopHostOs.LINUX) {
            OpenXrRuntimeStatus.Unavailable("OpenXR probing is currently available on Linux only.")
        } else {
            runCatching {
                loadProbeLibrary()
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

    private fun loadProbeLibrary() {
        val name = "libnuvio_openxr_probe.so"
        val packaged = System.getProperty("compose.application.resources.dir")
            ?.takeIf(String::isNotBlank)
            ?.let(::File)
            ?.resolve("native/linux/$name")
            ?.takeIf(File::isFile)
        if (packaged != null) {
            System.load(packaged.absolutePath)
            return
        }

        val resource = OpenXrRuntimeProbe::class.java.getResourceAsStream("/native/linux/$name")
            ?: error("Native OpenXR probe is not packaged.")
        val extracted = DesktopCache.installVersionedResources(
            "native-player-bridge/linux",
            mapOf(name to resource.use { it.readBytes() }),
        ).resolve(name)
        System.load(extracted.toFile().absolutePath)
    }

    @JvmStatic
    private external fun nativeRuntimeStatus(): String
}
