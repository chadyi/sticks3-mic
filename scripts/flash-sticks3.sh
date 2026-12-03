#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
FW_DIR="$ROOT_DIR/firmware"
PORT=""
MONITOR=false

while [[ $# -gt 0 ]]; do
    case "$1" in
        -p|--port)
            PORT="$2"
            shift 2
            ;;
        -m|--monitor)
            MONITOR=true
            shift
            ;;
        -h|--help)
            echo "Usage: $0 [-p /dev/cu.usbmodemXXXX] [-m|--monitor]"
            exit 0
            ;;
        *)
            echo "Unknown option: $1" >&2
            exit 1
            ;;
    esac
done

if ! command -v idf.py >/dev/null 2>&1; then
    IDF_PATH="${IDF_PATH:-$HOME/esp/esp-idf}"
    if [[ -f "$IDF_PATH/export.sh" ]]; then
        # shellcheck disable=SC1090
        source "$IDF_PATH/export.sh"
    else
        echo "Error: ESP-IDF not found. Source esp-idf/export.sh or set IDF_PATH." >&2
        exit 1
    fi
fi

# Ensure Xtensa ESP32-S3 toolchain is on PATH if installed under ~/.espressif/tools
if ! command -v xtensa-esp32s3-elf-gcc >/dev/null 2>&1; then
    XTENSA_BIN="$(find "${IDF_TOOLS_PATH:-$HOME/.espressif}/tools/xtensa-esp-elf" -type d -name bin 2>/dev/null | sort -V | tail -n 1 || true)"
    if [[ -n "$XTENSA_BIN" ]]; then
        export PATH="$XTENSA_BIN:$PATH"
    fi
fi

cd "$FW_DIR"
if [[ ! -f build/build.ninja ]]; then
    idf.py set-target esp32s3
fi

idf.py build

FLASH_CMD=(idf.py)
if [[ -n "$PORT" ]]; then
    FLASH_CMD+=(-p "$PORT")
fi
FLASH_CMD+=(flash)
if [[ "$MONITOR" == "true" ]]; then
    FLASH_CMD+=(monitor)
fi

echo "==> Running: ${FLASH_CMD[*]}"
"${FLASH_CMD[@]}"
