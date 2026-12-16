#!/usr/bin/env bash
#
# Build helper for the IDF version installed in this environment.
# Usage:
#   ./scripts/build.sh                 # idf.py build
#   ./scripts/build.sh menuconfig      # any idf.py subcommand, e.g. flash monitor
#   IDF_DIR=/path/to/esp-idf ./scripts/build.sh build
set -eo pipefail

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
IDF_DIR="${IDF_DIR:-$HOME/workspace_govee/esp-idf-govee-p4}"
PYTHON_BIN_DIR="${PYTHON_BIN_DIR:-$HOME/.pyenv/versions/3.11.15/bin}"

# This environment's IDF virtualenv is a Python 3.11 venv, while the default
# /usr/bin/python3 is 3.12. Put the matching interpreter first before export.
if [[ -d "$PYTHON_BIN_DIR" ]]; then
    export PATH="$PYTHON_BIN_DIR:$PATH"
fi

if [[ -z "${IDF_PATH:-}" || -z "$(command -v idf.py || true)" ]]; then
    if [[ ! -f "$IDF_DIR/export.sh" ]]; then
        echo "ESP-IDF export.sh not found at: $IDF_DIR" >&2
        echo "Set IDF_DIR to the ESP-IDF checkout you want to use." >&2
        exit 1
    fi
    # export.sh reads optional environment variables, so this script
    # intentionally runs without `set -u`.
    # shellcheck source=/dev/null
    source "$IDF_DIR/export.sh"
fi

cd "$PROJECT_DIR"
if [[ $# -eq 0 ]]; then
    set -- build
fi
idf.py "$@"
