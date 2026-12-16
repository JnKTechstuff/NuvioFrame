# Build and release workflow

## Packaging

- ARM64 Flatpak workflow: `.github/workflows/nuvio-aarch64-flatpak.yml`.
- Manifest: `scripts/linux/nuvio-flatpak.yml`.
- CI success confirms compilation/packaging only; headset validation is separate.
- Review workflow and Gradle/Flatpak caching after build-related edits. Preserve cache keys that allow unchanged dependencies and native components to be reused; avoid invalidating the whole cache for version-only edits.

## Version and artifact naming

- User convention: failed/incomplete build trials increment the final digit (`0.01.4`, `0.01.5`); do not add more decimal points or subdigits.
- Once the requested VR features work and a build is complete, move to the next minor label (e.g. `0.02`).
- Flatpak artifact filename must match the version, e.g. `NuvioFrame 0.01.5.flatpak`.
- User-facing build title convention: `NuvioFrame - <version> - VR Testing`.
- Verify the version and artifact filename agree across workflow, manifest/output, and release metadata before dispatch.

## Build execution preference

The user asked to pause the task once a build starts because builds can take many minutes. Complete implementation review, trigger the build, and stop active polling. Resume when the user supplies a result or requests follow-up.

Do not start a build while VR implementation changes remain unresolved or unreviewed. Do not claim device functionality from CI alone.

## Native crash capture

The Flatpak launcher writes HotSpot fatal error reports to `$XDG_CACHE_HOME/nuvio/crashes/hs_err_pid<PID>.log` and enables OS core dumps. On the next launch, the native bridge adds a redacted crash signature and report filename to `steamframe-hwdec.log`. On Steam Frame, check `~/.var/app/com.nuvio.media.desktop/cache/nuvio/crashes/` for the full report. The host can retrieve a matching core with `coredumpctl list --reverse -n 10` followed by `coredumpctl dump <PID> --output="$HOME/Downloads/nuvio-vr.core"`. Core dumps can contain playback URLs and credentials; use the fatal error report first and share a raw core only when needed.
