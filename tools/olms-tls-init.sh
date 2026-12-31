#!/bin/bash
# Copyright (C) 2026 Francesco Nano
#
# This file is part of the Open Live Mixing System (OLMS).
#
# OLMS is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
# GNU General Public License for more details.
#
# Created with AI collaboration. Visit: https://openlivemixingsystem.org/

# Generates a local self-signed ECDSA P-256 TLS certificate under /etc/olms/tls/
# for Dual-Port Option A HTTPS (:8443) remote Talkback getUserMedia() context.

set -euo pipefail

TLS_DIR="/etc/olms/tls"
DAYS=825
EXTRA_HOSTS=()

while [[ $# -gt 0 ]]; do
    case "$1" in
        --dir)
            TLS_DIR="$2"
            shift 2
            ;;
        --host)
            EXTRA_HOSTS+=("$2")
            shift 2
            ;;
        --days)
            DAYS="$2"
            shift 2
            ;;
        -h|--help)
            echo "Usage: olms tls-init [--dir /etc/olms/tls] [--host IP_OR_DNS ...] [--days 825]"
            exit 0
            ;;
        *)
            echo "[OLMS ERROR] Unknown option: $1" >&2
            exit 1
            ;;
    esac
done

if [[ "${EUID}" -ne 0 ]]; then
    echo "[OLMS ERROR] Please run as root: sudo olms tls-init" >&2
    exit 1
fi

if ! command -v openssl >/dev/null 2>&1; then
    echo "[OLMS ERROR] openssl not found." >&2
    exit 1
fi

mkdir -p "${TLS_DIR}"
chmod 0750 "${TLS_DIR}"

HOST_NAME="$(uname -n 2>/dev/null || echo olms)"
HOST_NAME="${HOST_NAME%%.*}"
SANS=("DNS:localhost" "DNS:${HOST_NAME}" "IP:127.0.0.1")

if command -v ip >/dev/null 2>&1; then
    while IFS= read -r ipaddr; do
        [[ -n "${ipaddr}" && "${ipaddr}" != "127."* ]] && SANS+=("IP:${ipaddr}")
    done < <(ip -4 -o addr show scope global 2>/dev/null | awk '{print $4}' | cut -d/ -f1)
fi

for h in "${EXTRA_HOSTS[@]}"; do
    if [[ "${h}" =~ ^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
        SANS+=("IP:${h}")
    else
        SANS+=("DNS:${h}")
    fi
done

SAN_LINE="$(IFS=,; echo "${SANS[*]}")"
TMP_CFG="$(mktemp)"
trap 'rm -f "${TMP_CFG}"' EXIT

cat > "${TMP_CFG}" <<EOF_CFG
[req]
default_bits       = 256
prompt             = no
default_md         = sha256
distinguished_name = dn
x509_extensions    = v3_ext

[dn]
CN = OLMS Local Stage (${HOST_NAME})

[v3_ext]
basicConstraints = critical,CA:FALSE
keyUsage = critical,digitalSignature,keyEncipherment
extendedKeyUsage = serverAuth
subjectAltName = ${SAN_LINE}
EOF_CFG

CRT_FILE="${TLS_DIR}/olms.crt"
KEY_FILE="${TLS_DIR}/olms.key"

openssl req -x509 -nodes -days "${DAYS}" \
    -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 \
    -keyout "${KEY_FILE}" \
    -out "${CRT_FILE}" \
    -config "${TMP_CFG}" >/dev/null 2>&1

if getent group audio >/dev/null 2>&1; then
    chown root:audio "${TLS_DIR}" "${CRT_FILE}" "${KEY_FILE}"
fi
chmod 0644 "${CRT_FILE}"
chmod 0640 "${KEY_FILE}"

echo "[OLMS] Generated local TLS certificate:"
echo "  cert : ${CRT_FILE}"
echo "  key  : ${KEY_FILE}"
echo "  SANs : ${SAN_LINE}"
echo "  days : ${DAYS}"
echo "[OLMS] Restart olms-media-gateway.service to activate HTTPS :8443."
