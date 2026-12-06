#!/usr/bin/env bash

set -eo pipefail

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$PROJECT_DIR"

usage() {
    echo "Usage: $0 <serial-port> [duration-seconds]" >&2
    echo "Example: $0 /dev/cu.usbmodem1101 3600" >&2
}

if [[ $# -eq 1 && "$1" == "--help" ]]; then
    usage
    exit 0
fi

if [[ $# -lt 1 || $# -gt 2 ]]; then
    usage
    exit 2
fi

PORT="$1"
DURATION="${2:-3600}"
if [[ ! "$DURATION" =~ ^[1-9][0-9]*$ ]]; then
    echo "Duration must be a positive whole number of seconds." >&2
    exit 2
fi
echo "Ensure no serial monitor is using $PORT."

if ! command -v idf.py >/dev/null 2>&1; then
    if [[ -n "${IDF_PATH:-}" && -f "$IDF_PATH/export.sh" ]]; then
        source "$IDF_PATH/export.sh"
    elif [[ -f "$HOME/.espressif/v6.1.1/esp-idf/export.sh" ]]; then
        source "$HOME/.espressif/v6.1.1/esp-idf/export.sh"
    else
        echo "ESP-IDF environment not found. Activate the EIM ESP-IDF 6.1.1 environment first." >&2
        exit 1
    fi
fi

if ! command -v idf.py >/dev/null 2>&1; then
    echo "idf.py is still unavailable after loading the ESP-IDF environment." >&2
    exit 1
fi

if ! command -v python3 >/dev/null 2>&1; then
    echo "python3 is required to create the recorder environment." >&2
    exit 1
fi

if ! python3 -c 'import sys; raise SystemExit(sys.version_info < (3, 9))'; then
    echo "Python 3.9 or newer is required for the host recorder." >&2
    exit 1
fi

VENV="$PROJECT_DIR/.venv"
if [[ ! -x "$VENV/bin/python" ]]; then
    python3 -m venv "$VENV"
fi
"$VENV/bin/python" -m pip install -r "$PROJECT_DIR/requirements.txt"

echo "Building ESP32-C6 firmware..."
idf.py build

echo "Flashing $PORT..."
idf.py -p "$PORT" flash

echo "Starting the drift recorder for $DURATION seconds..."
exec "$VENV/bin/python" "$PROJECT_DIR/tools/record_drift.py" \
    --port "$PORT" \
    --duration-seconds "$DURATION"
