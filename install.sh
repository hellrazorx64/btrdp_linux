#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$ROOT_DIR"

echo "=== LinuxRDP One-Shot Installer ==="

if [[ ! -d "$ROOT_DIR/third_party/freerdp3-install/lib" ]]; then
    echo "[Step 1/3] Building FreeRDP 3..."
    "$ROOT_DIR/scripts/build_freerdp3.sh"
else
    echo "[Step 1/3] FreeRDP 3 already built, skipping."
fi

echo "[Step 2/3] Building LinuxRDP..."
cmake -S "$ROOT_DIR" -B "$ROOT_DIR/build" -G Ninja
cmake --build "$ROOT_DIR/build" -j"$(nproc)"

echo "[Step 3/3] Installing libraries, binary, config, and systemd service..."
sudo mkdir -p /usr/local/lib/linuxrdp
sudo cp -a "$ROOT_DIR/third_party/freerdp3-install/lib"/lib*.so* /usr/local/lib/linuxrdp/
echo "/usr/local/lib/linuxrdp" | sudo tee /etc/ld.so.conf.d/linuxrdp.conf >/dev/null
if [[ -x "$ROOT_DIR/third_party/freerdp3-install/bin/winpr-hash" ]]; then
    sudo install -m 755 "$ROOT_DIR/third_party/freerdp3-install/bin/winpr-hash" /usr/local/bin/winpr-hash
fi
sudo ldconfig
"$ROOT_DIR/scripts/install_service.sh"

echo ""
echo "=== All done! Connect from Windows with: mstsc /v:<this-machine-ip> ==="
