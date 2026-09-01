#!/usr/bin/env bash
set -Eeuo pipefail

PROJECT_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="${PROJECT_ROOT}/build"

log()  { printf '\n[HTRA-TX] %s\n' "$*"; }
fail() { printf '\n[HTRA-TX] ERROR: %s\n' "$*" >&2; exit 1; }

# Archives or file copies may lose the executable bit on helper scripts.
# Once install.sh is started (directly or with `bash install.sh`), restore the
# executable permission for every shell script shipped with this project.
log "Ensuring all project shell scripts are executable"
while IFS= read -r -d '' script; do
    chmod a+x "${script}" || fail "Unable to make script executable: ${script}"
done < <(find "${PROJECT_ROOT}" -type f -name '*.sh' -print0)

missing_commands=()
for cmd in cmake gnuradio-config-info python3 sudo; do
    command -v "${cmd}" >/dev/null 2>&1 || missing_commands+=("${cmd}")
done
if (( ${#missing_commands[@]} > 0 )); then
    fail "Missing required command(s): ${missing_commands[*]}. Run ./install_dependencies.sh first."
fi

GR_VERSION="$(gnuradio-config-info --version)"
GR_PREFIX="$(gnuradio-config-info --prefix)"

# GNU Radio packages installed by Debian/Raspberry Pi OS normally live under
# /usr/lib/python3/dist-packages, while generic CMake/Python discovery can
# incorrectly choose /usr/lib/pythonX.Y/site-packages.  Installing the OOT
# module beside the *actual* gnuradio Python package avoids a split package
# where `import gnuradio` succeeds but `from gnuradio import htra` fails.
GNURADIO_PYTHON_ROOT="$(python3 - <<'PY'
import os
import gnuradio
print(os.path.dirname(os.path.dirname(os.path.realpath(gnuradio.__file__))))
PY
)"

[[ -n "${GNURADIO_PYTHON_ROOT}" ]] || \
    fail "Unable to determine GNU Radio Python package directory"
[[ -d "${GNURADIO_PYTHON_ROOT}/gnuradio" ]] || \
    fail "GNU Radio Python package not found under ${GNURADIO_PYTHON_ROOT}"

log "GNU Radio version:     ${GR_VERSION}"
log "GNU Radio prefix:      ${GR_PREFIX}"
log "GNU Radio Python root: ${GNURADIO_PYTHON_ROOT}"

if [[ ! -f /opt/h2api/inc/h2_api.h ]]; then
    log "Installing the bundled H2 SDK under /opt/h2api"
    sudo sh "${PROJECT_ROOT}/Install_H2_SDK/install_h2_lib.sh"
else
    log "Existing H2 SDK detected: /opt/h2api"
fi

# The vendor installer registers an entire directory containing private libusb
# and other libraries globally.  That can contaminate a GNU Radio/Qt process.
# The new design loads those libraries only inside htra_tx_worker.
"${PROJECT_ROOT}/isolate_h2_runtime.sh"

log "Installing H2 calibration files"
HTRA_WORKER_BIN_DIR="${GR_PREFIX}/bin" "${PROJECT_ROOT}/CopyCalFile.sh"

log "Configuring OOT module"
rm -rf "${BUILD_DIR}"
cmake -S "${PROJECT_ROOT}" -B "${BUILD_DIR}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="${GR_PREFIX}" \
    -DGR_PYTHON_DIR="${GNURADIO_PYTHON_ROOT}" \
    -DPYTHON_EXECUTABLE="$(command -v python3)"

log "Building OOT module and isolated H2 worker"
cmake --build "${BUILD_DIR}" -j"$(nproc)"

log "Running tests"
ctest --test-dir "${BUILD_DIR}" --output-on-failure

log "Installing OOT module"
sudo cmake --install "${BUILD_DIR}"
sudo ldconfig

log "Verifying installation"
"${PROJECT_ROOT}/verify_install.sh"

log "Installation completed. Fully restart GNU Radio Companion before testing."
