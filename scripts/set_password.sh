#!/usr/bin/env bash
set -euo pipefail

if [[ $# -lt 1 ]]; then
    echo "Usage: $0 <username>"
    exit 1
fi

USERNAME="$1"
TARGET_USER="${SUDO_USER:-$USER}"
SAM_FILE="${SAM_FILE:-/etc/linuxrdp/sam}"

read -r -s -p "Enter RDP password for $USERNAME: " PASSWORD
echo ""

HASH_BIN="$(command -v winpr-hash || echo "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/third_party/freerdp3-install/bin/winpr-hash")"
if [[ ! -x "$HASH_BIN" ]]; then
    echo "Error: winpr-hash not found. Run ./install.sh first."
    exit 1
fi

NTLM_HASH="$("$HASH_BIN" -u "$USERNAME" -p "$PASSWORD" -f sam | tail -n 1)"

sudo mkdir -p "$(dirname "$SAM_FILE")"
if [[ -f "$SAM_FILE" ]]; then
    sudo grep -v "^${USERNAME}:" "$SAM_FILE" | sudo tee "${SAM_FILE}.tmp" >/dev/null || true
    echo "$NTLM_HASH" | sudo tee -a "${SAM_FILE}.tmp" >/dev/null
    sudo mv "${SAM_FILE}.tmp" "$SAM_FILE"
else
    echo "$NTLM_HASH" | sudo tee "$SAM_FILE" >/dev/null
fi

sudo chown "$TARGET_USER:$TARGET_USER" "$SAM_FILE"
sudo chmod 600 "$SAM_FILE"

echo "NLA credentials saved to $SAM_FILE for user '$USERNAME'."
echo "Restarting linuxrdp..."
sudo systemctl restart linuxrdp 2>/dev/null || true
