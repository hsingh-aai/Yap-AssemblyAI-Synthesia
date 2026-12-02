#!/usr/bin/env bash
# Run idf.py with ESP-IDF's environment loaded.
#   tools/idf.sh -C firmware/yap build
#   tools/idf.sh -C firmware/yap -p /dev/cu.usbmodem1101 flash monitor
# Uses ESP-IDF 5.5 in ~/esp. The LiveKit ESP32 SDK needs >= 5.4.
set -euo pipefail
export IDF_PATH="${IDF_PATH:-$HOME/esp/esp-idf-v5.5}"
# ESP-IDF looks for a venv named after whatever python3 is first on PATH. Homebrew
# moved to 3.15, but the env here was created with 3.14, so name it explicitly.
if [ -z "${IDF_PYTHON_ENV_PATH:-}" ]; then
  IDF_PYTHON_ENV_PATH=$(ls -d "$HOME"/.espressif/python_env/idf5.5_py3.*_env 2>/dev/null | tail -1)
  export IDF_PYTHON_ENV_PATH
fi
# shellcheck disable=SC1091
. "$IDF_PATH/export.sh" >/dev/null
exec idf.py "$@"
