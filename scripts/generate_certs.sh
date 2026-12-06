#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CERT_DIR="${CERT_DIR:-$ROOT_DIR/certs}"
mkdir -p "$CERT_DIR"

CA_KEY="$CERT_DIR/linuxrdp-ca.key"
CA_CRT="$CERT_DIR/linuxrdp-ca.crt"
SRV_KEY="$CERT_DIR/server.key"
SRV_CSR="$CERT_DIR/server.csr"
SRV_CRT="$CERT_DIR/server.crt"
EXT_FILE="$CERT_DIR/server.ext"

# 1. Generate local Root CA if it doesn't exist yet (reusable across all your Linux machines).
if [[ ! -f "$CA_KEY" || ! -f "$CA_CRT" ]]; then
    echo "[1/2] Generating LinuxRDP Local Root CA..."
    openssl req -x509 -new -nodes -newkey rsa:4096 \
        -keyout "$CA_KEY" \
        -out "$CA_CRT" \
        -days 3650 \
        -subj "/CN=LinuxRDP Local Root CA"
else
    echo "[1/2] Reusing existing Root CA: $CA_CRT"
fi

# 2. Build SAN list from hostname, local IPs, and any extra args.
HOST_SHORT="$(hostname -s 2>/dev/null || hostname)"
HOST_FQDN="$(hostname -f 2>/dev/null || echo "$HOST_SHORT")"

SAN_ENTRIES=("DNS:localhost" "DNS:$HOST_SHORT")
if [[ "$HOST_FQDN" != "$HOST_SHORT" ]]; then
    SAN_ENTRIES+=("DNS:$HOST_FQDN")
fi
SAN_ENTRIES+=("IP:127.0.0.1")

for ip in $(hostname -I 2>/dev/null || true); do
    if [[ "$ip" =~ ^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
        SAN_ENTRIES+=("IP:$ip")
    fi
done

for extra in "$@"; do
    if [[ "$extra" =~ ^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
        SAN_ENTRIES+=("IP:$extra")
    else
        SAN_ENTRIES+=("DNS:$extra")
    fi
done

SAN_LINE="$(IFS=,; echo "${SAN_ENTRIES[*]}")"

cat > "$EXT_FILE" <<EOF
authorityKeyIdentifier=keyid,issuer
basicConstraints=CA:FALSE
keyUsage=digitalSignature,keyEncipherment
extendedKeyUsage=serverAuth
subjectAltName=$SAN_LINE
EOF

echo "[2/2] Generating server certificate with SANs: $SAN_LINE"
openssl req -new -nodes -newkey rsa:2048 \
    -keyout "$SRV_KEY" \
    -out "$SRV_CSR" \
    -subj "/CN=$HOST_SHORT"

openssl x509 -req -in "$SRV_CSR" \
    -CA "$CA_CRT" -CAkey "$CA_KEY" -CAcreateserial \
    -out "$SRV_CRT" \
    -days 1095 -sha256 \
    -extfile "$EXT_FILE"

rm -f "$SRV_CSR" "$EXT_FILE"
chmod 600 "$CA_KEY" "$SRV_KEY"

echo ""
echo "Generated:"
echo "  CA cert (install ONCE on Windows): $CA_CRT"
echo "  Server cert:                       $SRV_CRT"
echo "  Server key:                        $SRV_KEY"
echo ""
echo "On Windows (Admin PowerShell):"
echo "  Import-Certificate -FilePath linuxrdp-ca.crt -CertStoreLocation Cert:\\LocalMachine\\Root"
