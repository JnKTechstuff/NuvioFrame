#!/bin/sh
# Launcher used inside the Flatpak bundle
if [ -r /opt/steamvr/steamxr_linuxarm64.json ]; then
    export XR_RUNTIME_JSON=/opt/steamvr/steamxr_linuxarm64.json
    export LD_LIBRARY_PATH="/opt/steamvr/bin/linuxarm64:${LD_LIBRARY_PATH:-}"
fi
exec /app/opt/Nuvio/bin/Nuvio "$@"
