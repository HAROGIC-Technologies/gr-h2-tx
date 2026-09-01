#!/usr/bin/env bash
set -Eeuo pipefail

fail() { printf '[HTRA-TX] FAIL: %s\n' "$*" >&2; exit 1; }
pass() { printf '[HTRA-TX] PASS: %s\n' "$*"; }

command -v python3 >/dev/null 2>&1 || fail "python3 not found"
command -v gnuradio-config-info >/dev/null 2>&1 || fail "GNU Radio not found"

GR_PREFIX="$(gnuradio-config-info --prefix)"
WORKER="${GR_PREFIX}/bin/htra_tx_worker"
PYTHON_DIR="$(python3 - <<'PY'
import os
print(os.path.dirname(os.path.realpath('/proc/self/exe')))
PY
)"
GNURADIO_PYTHON_ROOT="$(python3 - <<'PY'
import os
import gnuradio
print(os.path.dirname(os.path.dirname(os.path.realpath(gnuradio.__file__))))
PY
)"
HTRA_PYTHON_DIR="${GNURADIO_PYTHON_ROOT}/gnuradio/htra"

[[ -x "${WORKER}" ]] || fail "H2 TX worker not found: ${WORKER}"
pass "isolated H2 TX worker installed: ${WORKER}"

[[ -f "${WORKER%/*}/CalFile/132.ini" ]] || fail "worker CalFile/132.ini not found"
pass "worker required CalFile/132.ini is available"

[[ -f "${PYTHON_DIR}/CalFile/132.ini" ]] || fail "Python CalFile/132.ini not found"
pass "Python CalFile is available at ${PYTHON_DIR}/CalFile"

[[ -f "${HTRA_PYTHON_DIR}/__init__.py" ]] || \
    fail "HTRA Python package is not installed beside GNU Radio: ${HTRA_PYTHON_DIR}"
pass "HTRA Python package is installed beside GNU Radio: ${HTRA_PYTHON_DIR}"

python3 - <<'PY' || exit 1
from gnuradio import htra
print('[HTRA-TX] PASS: imported gnuradio.htra')
print('[HTRA-TX] PASS: htra_sink =', htra.htra_sink)
sink = htra.htra_sink(
    'USB', 0, '192.168.1.100', 'fc32', 'internal', 'internal', 100e6,
    'bus', 'sweep', 'rising', False, 'sweep', 'rising', 1, 1e6, 'auto',
    [1e9], [-20.0], ['power_dbm'], ['tx'])
print('[HTRA-TX] PASS: full HTRA: IQ Sink constructor is available')
del sink
PY

ldd "${WORKER}" | grep -q 'libh2api' || fail "worker is not linked to libh2api"
ldd "${WORKER}" | grep -q 'not found' && fail "worker has unresolved shared libraries"
pass "worker H2 SDK dependencies resolve"

PY_BINDING="$(python3 - <<'PY'
from gnuradio.htra import htra_python
print(htra_python.__file__)
PY
)"
if ldd "${PY_BINDING}" | grep -q 'libh2api'; then
    fail "GNU Radio Python module still loads libh2api in the Qt process"
fi
pass "GNU Radio/Qt process is isolated from libh2api"

GRC_FILE="${GR_PREFIX}/share/gnuradio/grc/blocks/htra_htra_sink.block.yml"
[[ -f "${GRC_FILE}" ]] || fail "GRC block file not found: ${GRC_FILE}"
pass "GRC block installed: ${GRC_FILE}"
grep -q "label: 'HTRA: IQ Sink'" "${GRC_FILE}" || fail "GRC label is not HTRA: IQ Sink"
grep -q "id: physical_interface" "${GRC_FILE}" || fail "Physical Interface parameter missing"
grep -q "id: num_channels" "${GRC_FILE}" || fail "Num Channels parameter missing"
pass "HTRA: IQ Sink interface parameters installed"

printf '\n[HTRA-TX] Verification completed successfully.\n'
