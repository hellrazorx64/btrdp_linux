#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TARGET_USER="${SUDO_USER:-$USER}"
TARGET_HOME="$(eval echo "~$TARGET_USER")"

if [[ ! -x "$ROOT_DIR/build/linuxrdp" ]]; then
    echo "Binary not built yet — running full installer ($ROOT_DIR/install.sh)..."
    exec "$ROOT_DIR/install.sh"
fi

echo "[1/4] Ensuring Xorg dummy driver, xvfb, xsel, xclip, pulseaudio-utils, qrencode, zenity, and python3-tk are installed..."
sudo apt-get install -y xserver-xorg-core xserver-xorg-video-dummy xvfb xsel xclip pulseaudio-utils x11-xserver-utils qrencode zenity python3-tk

echo "[2/4] Installing binaries to /usr/local/bin/..."
sudo install -m 755 "$ROOT_DIR/build/linuxrdp" /usr/local/bin/linuxrdp
sudo install -m 755 "$ROOT_DIR/scripts/btrdp" /usr/local/bin/btrdp
sudo install -m 755 "$ROOT_DIR/scripts/btrdp-2fa-gate" /usr/local/bin/btrdp-2fa-gate
sudo install -m 755 "$ROOT_DIR/scripts/btrdp-drop" /usr/local/bin/btrdp-drop

echo "[3/4] Installing config, Xorg dummy config, and TLS certs to /etc/linuxrdp/..."
sudo mkdir -p /etc/linuxrdp/certs /etc/X11
sudo install -m 644 "$ROOT_DIR/config/xorg-linuxrdp.conf" /etc/X11/xorg-linuxrdp.conf
if [[ ! -f /etc/linuxrdp/linuxrdp.conf ]]; then
    sudo install -m 644 "$ROOT_DIR/config/linuxrdp.conf" /etc/linuxrdp/linuxrdp.conf
fi
if [[ ! -f /etc/linuxrdp/certs/server.crt ]]; then
    if [[ -f "$ROOT_DIR/certs/server.crt" && -f "$ROOT_DIR/certs/server.key" ]]; then
        sudo install -m 644 "$ROOT_DIR/certs/server.crt" /etc/linuxrdp/certs/server.crt
        sudo install -m 600 "$ROOT_DIR/certs/server.key" /etc/linuxrdp/certs/server.key
    else
        sudo openssl req -x509 -newkey rsa:2048 -nodes \
            -keyout /etc/linuxrdp/certs/server.key \
            -out /etc/linuxrdp/certs/server.crt \
            -days 365 -subj "/CN=linuxrdp"
    fi
    sudo chown -R "$TARGET_USER:$TARGET_USER" /etc/linuxrdp/certs
fi

echo "[4/4] Installing & enabling systemd service (linuxrdp.service) for user $TARGET_USER..."
if systemctl is-active --quiet xrdp 2>/dev/null; then
    echo "Note: xrdp is currently active on port 3389. Stopping/disabling xrdp so linuxrdp can bind 3389..."
    sudo systemctl disable --now xrdp xrdp-sesman || true
fi
sed -e "s|__USER__|$TARGET_USER|g" -e "s|__HOME__|$TARGET_HOME|g" \
    "$ROOT_DIR/config/linuxrdp.service" | sudo tee /etc/systemd/system/linuxrdp.service >/dev/null
sudo systemctl daemon-reload
sudo systemctl enable --now linuxrdp.service

if [[ ! -f /etc/linuxrdp/sam ]]; then
    echo ""
    echo "No RDP password configured yet — setting NLA password for '$TARGET_USER' now:"
    /usr/local/bin/btrdp set-password "$TARGET_USER"
fi

echo "Done! Check status with: btrdp status"
echo "Edit /etc/linuxrdp/linuxrdp.conf to switch session=auto / xfce4-session / startplasma-x11"
