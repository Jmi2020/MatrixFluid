#!/bin/bash
# Build MatrixFluid and install it over Wi-Fi.
#
#   tools/ota.sh                       build, then update matrixfluid.local
#   tools/ota.sh --host 192.168.4.1    use the device's own network
#   tools/ota.sh --file some.bin       install an existing file without building
set -euo pipefail

host=matrixfluid.local
file=
while [ $# -gt 0 ]; do
    case "$1" in
        --host) host=${2:?--host needs a value}; shift 2 ;;
        --file) file=${2:?--file needs a value}; shift 2 ;;
        -h|--help) sed -n '2,6s/^# \{0,1\}//p' "$0"; exit 0 ;;
        *) echo "Unknown option: $1 (see --help)" >&2; exit 2 ;;
    esac
done

if [ -z "$file" ]; then
    cd "$(dirname "$0")/.."
    if ! command -v idf.py >/dev/null; then
        # ESP-IDF looks for an environment that matches the system's current Python version. After a
        # Python upgrade that one does not exist, so name the installed one.
        if [ -z "${IDF_PYTHON_ENV_PATH:-}" ]; then
            for env in "${IDF_TOOLS_PATH:-$HOME/.espressif}"/python_env/idf5.5_py*_env; do
                [ -x "$env/bin/python" ] && export IDF_PYTHON_ENV_PATH="$env"
            done
        fi
        # shellcheck disable=SC1091
        . "${IDF_PATH:-$HOME/esp/v5.5/esp-idf}/export.sh" >/dev/null || {
            echo "ESP-IDF 5.5 could not be started. Run its install.sh once, then try again" >&2; exit 1; }
    fi
    # A folder of its own: build/ may have been set up by an editor with a different Python version,
    # which ESP-IDF refuses to mix. Only this folder is ever cleared.
    out=build/ota
    used=$(sed -n 's/^PYTHON:[A-Z]*=//p' "$out/CMakeCache.txt" 2>/dev/null || true)
    if [ -n "$used" ] && [ "$used" != "${IDF_PYTHON_ENV_PATH:-}/bin/python" ]; then
        rm -rf "$out"
    fi
    idf.py -B "$out" build
    file=$out/MatrixFluid.bin
fi
[ -f "$file" ] || { echo "No such file: $file" >&2; exit 1; }

# Prints: slot version uptime_s confirming rolled_back ("-" for empty values)
status() {
    # An empty or cut-off answer is normal while the device restarts: fail quietly, the caller retries.
    curl -4 -fsS --max-time 5 "http://$host/api/status" 2>/dev/null | /usr/bin/python3 -c '
import json, sys
s = json.load(sys.stdin); f = s["firmware"]
print(f["slot"], f["version"] or "-", s["uptime_s"], int(f["confirming"]), f["rolled_back"] or "-")' 2>/dev/null
}

before=$(status) || { echo "Cannot reach the device at http://$host/" >&2; exit 1; }
read -r old_slot old_version _ confirming _ <<<"$before"
if [ "$confirming" = 1 ]; then
    echo "The device is still checking $old_version. Try again in a minute." >&2
    exit 1
fi
echo "Device runs $old_version from $old_slot. Uploading $(basename "$file")..."

started=$(date +%s)
reply=$(curl -4 -sS --max-time 300 -w '\n%{http_code}' -H 'X-MatrixFluid: 1' -H 'Expect:' \
    -H 'Content-Type: application/octet-stream' --data-binary "@$file" "http://$host/api/ota") || true
code=${reply##*$'\n'}
if [ "$code" = 000 ] || [ -z "$code" ]; then
    # The connection can also drop after the device accepted the firmware, so ask it.
    echo "The connection was lost. Checking what the device did..."
elif [ "$code" != 200 ]; then
    echo "The device refused the update: ${reply%$'\n'*}" >&2
    exit 1
fi
uploaded=$(date +%s)
[ "$code" != 200 ] || echo "Uploaded in $((uploaded - started)) s. The device checks the new version for about a minute..."

while [ $(($(date +%s) - uploaded)) -lt 210 ]; do
    sleep 2
    now=$(status) || continue
    read -r slot version uptime confirming rolled_back <<<"$now"
    if [ "$code" != 200 ] && [ "$slot" = "$old_slot" ] && [ "$uptime" -gt $(($(date +%s) - started)) ] && [ $(($(date +%s) - uploaded)) -gt 45 ]; then
        echo "The upload was interrupted. The firmware is unchanged." >&2
        exit 1
    fi
    # Ignore answers from before the restart, and wait for the device's own health check.
    [ "$uptime" -le $(($(date +%s) - uploaded)) ] && [ "$confirming" = 0 ] || continue
    if [ "$slot" != "$old_slot" ]; then
        echo "Done: running $version from $slot, confirmed."
        exit 0
    fi
    echo "The update was not completed (undone: $rolled_back). Still running $version." >&2
    exit 1
done
echo "No answer from the device within 210 s. Check its power, then open http://$host/" >&2
[ "$host" != 192.168.4.1 ] || echo "This computer may have left the device's own network during the restart. Join MatrixFluid-Config again." >&2
exit 1
