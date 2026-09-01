#!/usr/bin/env bash
set -Eeuo pipefail

CONF_FILE="/etc/ld.so.conf.d/00-h2api.conf"
BACKUP_FILE="/etc/ld.so.conf.d/00-h2api.conf.disabled-by-gr-htra"

log() { printf '[HTRA-TX] %s\n' "$*"; }

if [[ "${HTRA_KEEP_GLOBAL_H2_RUNTIME:-0}" == "1" ]]; then
    log "Keeping the vendor H2 library directory globally registered by request"
    exit 0
fi

if [[ -f "${CONF_FILE}" ]] && grep -q '/opt/h2api/lib/' "${CONF_FILE}"; then
    log "Isolating the vendor H2 runtime from the GNU Radio/Qt process"
    log "Moving ${CONF_FILE} to ${BACKUP_FILE}"
    sudo mv -f "${CONF_FILE}" "${BACKUP_FILE}"
    sudo ldconfig
else
    log "No globally registered H2 runtime path needs isolation"
    sudo ldconfig
fi
