#!/usr/bin/env bash
set -Eeuo pipefail

PROJECT_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

log()  { printf '\n[HTRA-TX-DEPS] %s\n' "$*"; }
fail() { printf '\n[HTRA-TX-DEPS] ERROR: %s\n' "$*" >&2; exit 1; }

# Restore executable permission on every shell helper. This makes the
# dependency installer a useful first entry point after extracting the archive.
log "Ensuring all project shell scripts are executable"
while IFS= read -r -d '' script; do
    chmod a+x "${script}" || fail "Unable to make script executable: ${script}"
done < <(find "${PROJECT_ROOT}" -type f -name '*.sh' -print0)

# This helper currently targets the Debian/Ubuntu environment used by the
# GNU Radio 3.10 HTRA TX project.  The project itself may also build on other
# distributions, but their package names are not identical.
command -v apt-get >/dev/null 2>&1 || \
    fail "This dependency installer currently supports Debian/Ubuntu systems with apt-get."

if [[ "${EUID}" -eq 0 ]]; then
    SUDO=()
else
    command -v sudo >/dev/null 2>&1 || fail "sudo is required when not running as root"
    SUDO=(sudo)
fi

PACKAGES=(
    build-essential
    cmake
    gnuradio
    gnuradio-dev
    python3
    python3-dev
    python3-pygccxml
    pybind11-dev
    pkg-config
    libgomp1
    xterm
)

log "Installing GNU Radio OOT build dependencies"
log "Packages: ${PACKAGES[*]}"

"${SUDO[@]}" apt-get update
"${SUDO[@]}" env DEBIAN_FRONTEND=noninteractive \
    apt-get install -y "${PACKAGES[@]}"

log "Checking installed tools"
for cmd in cmake gnuradio-config-info python3 pkg-config; do
    command -v "${cmd}" >/dev/null 2>&1 || fail "Required command was not installed: ${cmd}"
done

python3 - <<'PY' || fail "Python dependency check failed"
import pygccxml
print('[HTRA-TX-DEPS] pygccxml:', getattr(pygccxml, '__version__', 'available'))
PY

GR_VERSION="$(gnuradio-config-info --version)"
GR_PREFIX="$(gnuradio-config-info --prefix)"
log "GNU Radio version: ${GR_VERSION}"
log "GNU Radio prefix:  ${GR_PREFIX}"

case "${GR_VERSION}" in
    3.10*) ;;
    *)
        log "WARNING: this project is developed and tested against GNU Radio 3.10.x; detected ${GR_VERSION}"
        ;;
esac

log "Dependency installation completed"
log "Next step: cd ${PROJECT_ROOT} && ./install.sh"
