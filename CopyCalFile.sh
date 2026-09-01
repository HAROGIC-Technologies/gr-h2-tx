#!/usr/bin/env bash
set -Eeuo pipefail

PROJECT_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC_DIR="${PROJECT_ROOT}/CalFile"
PERSIST_DIR="${HTRA_CAL_INSTALL_DIR:-/usr/local/share/gr-htra/CalFile}"

log()  { printf '[HTRA-TX] %s\n' "$*"; }
fail() { printf '[HTRA-TX] ERROR: %s\n' "$*" >&2; exit 1; }

command -v python3 >/dev/null 2>&1 || fail "python3 is required"
command -v gnuradio-config-info >/dev/null 2>&1 || fail "GNU Radio is required"
command -v sudo >/dev/null 2>&1 || fail "sudo is required"

[[ -d "${SRC_DIR}" ]] || fail "CalFile source directory not found: ${SRC_DIR}"
[[ -f "${SRC_DIR}/132.ini" ]] || fail "132.ini not found in ${SRC_DIR}"

# Only 132.ini is required. Any .txt files present in CalFile are optional
# compatibility files: they are copied if present, but never required.
shopt -s nullglob

PYTHON_DIR="$(python3 - <<'PY'
import os
print(os.path.dirname(os.path.realpath('/proc/self/exe')))
PY
)"
GR_PREFIX="$(gnuradio-config-info --prefix)"
WORKER_BIN_DIR="${HTRA_WORKER_BIN_DIR:-${GR_PREFIX}/bin}"

log "Installing calibration files to ${PERSIST_DIR}"
sudo install -d -m 0755 "${PERSIST_DIR}"
for file in "${SRC_DIR}"/*.ini ; do
    [[ -f "${file}" ]] || continue
    sudo install -m 0644 "${file}" "${PERSIST_DIR}/$(basename "${file}")"
done

link_calfile_dir() {
    local executable_dir="$1"
    local cal_path="${executable_dir}/CalFile"

    sudo install -d -m 0755 "${executable_dir}"

    if [[ -d "${cal_path}" && ! -L "${cal_path}" ]]; then
        log "${cal_path} is a real directory; copying calibration files into it"
        for file in "${PERSIST_DIR}"/*.ini ; do
            [[ -f "${file}" ]] || continue
            sudo install -m 0644 "${file}" "${cal_path}/$(basename "${file}")"
        done
    else
        sudo ln -sfn "${PERSIST_DIR}" "${cal_path}"
        log "Linked ${cal_path} -> ${PERSIST_DIR}"
    fi

    [[ -f "${cal_path}/132.ini" ]] || fail "132.ini is not visible at ${cal_path}"
}

link_calfile_dir "${PYTHON_DIR}"
if [[ "${WORKER_BIN_DIR}" != "${PYTHON_DIR}" ]]; then
    link_calfile_dir "${WORKER_BIN_DIR}"
fi

log "CalFile installation completed"
log "Python view: ${PYTHON_DIR}/CalFile"
log "Worker view: ${WORKER_BIN_DIR}/CalFile"
