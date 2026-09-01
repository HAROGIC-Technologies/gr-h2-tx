#!/usr/bin/env bash
set -Eeuo pipefail

PROJECT_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="${PROJECT_ROOT}/build"
PERSIST_DIR="${HTRA_CAL_INSTALL_DIR:-/usr/local/share/gr-htra/CalFile}"
GR_PREFIX="$(gnuradio-config-info --prefix 2>/dev/null || printf '/usr/local')"

if [[ -d "${BUILD_DIR}" ]]; then
    sudo cmake --build "${BUILD_DIR}" --target uninstall || true
fi

PYTHON_DIR="$(python3 - <<'PY'
import os
print(os.path.dirname(os.path.realpath('/proc/self/exe')))
PY
)"

for link_path in "${PYTHON_DIR}/CalFile" "${GR_PREFIX}/bin/CalFile"; do
    if [[ -L "${link_path}" ]]; then
        target="$(readlink -f "${link_path}" 2>/dev/null || true)"
        if [[ "${target}" == "${PERSIST_DIR}" ]]; then
            sudo rm -f "${link_path}"
        fi
    fi
done

sudo rm -rf "${PERSIST_DIR}"

CONF_FILE="/etc/ld.so.conf.d/00-h2api.conf"
BACKUP_FILE="/etc/ld.so.conf.d/00-h2api.conf.disabled-by-gr-htra"
if [[ -f "${BACKUP_FILE}" && ! -e "${CONF_FILE}" ]]; then
    sudo mv "${BACKUP_FILE}" "${CONF_FILE}"
fi
sudo ldconfig

printf '[HTRA-TX] OOT module, helper, and installed CalFile copy removed. H2 SDK remains under /opt/h2api.\n'
