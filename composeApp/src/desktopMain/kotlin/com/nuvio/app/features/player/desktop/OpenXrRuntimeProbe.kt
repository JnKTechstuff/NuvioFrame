package com.nuvio.app.features.player.desktop

import co.touchlab.kermit.Logger
import com.nuvio.app.core.storage.DesktopCache
import java.io.File
import java.util.concurrent.atomic.AtomicBoolean

internal sealed interface OpenXrRuntimeStatus {
    data class Available(val runtimeName: String, val diagnostics: String) : OpenXrRuntimeStatus
    data class Unavailable(val reason: String) : OpenXrRuntimeStatus
}

internal object OpenXrRuntimeProbe {
    private val log = Logger.withTag("OpenXrRuntimeProbe")
    private val preloadStarted = AtomicBoolean(false)
    private val status: OpenXrRuntimeStatus by lazy(LazyThreadSafetyMode.PUBLICATION) {
        if (DesktopHostOs.current != DesktopHostOs.LINUX) {
            OpenXrRuntimeStatus.Unavailable("OpenXR probing is currently available on Linux only.")
        } else {
            runCatching {
                loadProbeLibrary()
                val raw = nativeRuntimeStatus()
                if (raw.startsWith("available:")) {
                    val details = raw.removePrefix("available:")
                    OpenXrRuntimeStatus.Available(
                        runtimeName = details.substringBefore(';').ifBlank { "OpenXR runtime" },
                        diagnostics = details.substringAfter(';', ""),
                    )
                } else {
                    OpenXrRuntimeStatus.Unavailable(
                        raw.removePrefix("unavailable:").ifBlank { "No active OpenXR runtime." },
                    )
                }
            }.getOrElse { error ->
                OpenXrRuntimeStatus.Unavailable(error.message ?: error.javaClass.simpleName)
            }
        }
    }

    fun current(): OpenXrRuntimeStatus = status

    fun preloadAsync() {
        if (DesktopHostOs.current != DesktopHostOs.LINUX || !preloadStarted.compareAndSet(false, true)) return
        Thread {
            when (val probe = current()) {
                is OpenXrRuntimeStatus.Available ->
                    log.i { "startup probe: runtime=${probe.runtimeName}; ${probe.diagnostics}" }
                is OpenXrRuntimeStatus.Unavailable ->
                    log.w { "startup probe unavailable: ${probe.reason}" }
            }
        }.apply {
            name = "nuvio-openxr-probe"
            isDaemon = true
            start()
        }
    }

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
        val extracted = DesktopCache.installVersionedFiles(
            "native-player-bridge/linux",
            mapOf(name to resource.use { it.readBytes() }),
        ).resolve(name)
        System.load(extracted.toFile().absolutePath)
    }

    @JvmStatic
    private external fun nativeRuntimeStatus(): String
}

internal fun preloadOpenXrRuntimeProbeAsync() = OpenXrRuntimeProbe.preloadAsync()
