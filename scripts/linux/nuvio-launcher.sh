#!/bin/sh
# Launcher used inside the Flatpak bundle
if [ -z "${SSL_CERT_FILE:-}" ]; then
    for ca_bundle in /etc/ssl/cert.pem /etc/pki/tls/cert.pem /etc/ssl/certs/ca-certificates.crt; do
        if [ -r "$ca_bundle" ]; then
            export SSL_CERT_FILE="$ca_bundle"
            break
        fi
    done
fi
if [ -z "${XR_RUNTIME_JSON:-}" ] && [ -r /opt/steamvr/steamxr_linuxarm64.json ]; then
    export XR_RUNTIME_JSON=/opt/steamvr/steamxr_linuxarm64.json
fi
if [ "${XR_RUNTIME_JSON:-}" = /opt/steamvr/steamxr_linuxarm64.json ]; then
    export LD_LIBRARY_PATH="/opt/steamvr/bin/linuxarm64:${LD_LIBRARY_PATH:-}"
fi
crash_dir="${XDG_CACHE_HOME:-$HOME/.cache}/nuvio/crashes"
if mkdir -p "$crash_dir"; then
    export JAVA_TOOL_OPTIONS="${JAVA_TOOL_OPTIONS:+$JAVA_TOOL_OPTIONS }-XX:ErrorFile=$crash_dir/hs_err_pid%p.log"
fi
# Let the host's coredump handler retain a native stack and memory snapshot.
ulimit -c unlimited 2>/dev/null || :
exec /app/opt/Nuvio/bin/Nuvio "$@"
