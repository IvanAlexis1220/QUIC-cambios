#!/usr/bin/env bash
# Genera el certificado autofirmado del servidor QUIC (receptor) en certs/.
# El cliente no lo verifica (quic_config::CLIENT_SKIP_CERT_VERIFY), así que
# basta con uno autofirmado. Se usa EC P-256: certificado ~500 B en vez de
# ~1 KB con RSA, lo que acorta el vuelo del handshake sobre RF.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${1:-$ROOT/certs}"
mkdir -p "$OUT"
openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes \
    -keyout "$OUT/key.pem" -out "$OUT/cert.pem" -days 3650 \
    -subj "/CN=video-multipath-receiver" 2>/dev/null
echo "Certificado en $OUT/cert.pem y $OUT/key.pem"
