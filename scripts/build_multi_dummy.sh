#!/usr/bin/env bash
set -euo pipefail

# Builds and installs a multi-CRTC xf86-video-dummy driver (4 real RandR outputs:
# DUMMY0..DUMMY3) so XFCE, KDE, MATE, and Cinnamon see true separate physical monitors.
ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SRC_DIR="$ROOT_DIR/third_party/xf86-video-dummy"

echo "[multi-dummy] Installing Xorg driver build dependencies..."
sudo apt-get install -y git autoconf automake libtool xutils-dev xserver-xorg-dev

mkdir -p "$ROOT_DIR/third_party"
if [[ ! -d "$SRC_DIR/.git" ]]; then
    git clone --depth 1 https://github.com/Xpra-org/xf86-video-dummy.git "$SRC_DIR"
fi

cd "$SRC_DIR"
./autogen.sh --prefix=/usr
make -j"$(nproc)"
sudo make install
echo "[multi-dummy] Installed multi-output dummy_drv.so"
