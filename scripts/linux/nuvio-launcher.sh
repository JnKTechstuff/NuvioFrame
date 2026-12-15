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
exec /app/opt/Nuvio/bin/Nuvio "$@"
