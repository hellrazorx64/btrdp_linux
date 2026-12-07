#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SRC_DIR="$ROOT_DIR/third_party/freerdp3-src"
BUILD_DIR="$ROOT_DIR/third_party/freerdp3-build"
INSTALL_DIR="$ROOT_DIR/third_party/freerdp3-install"

echo "[1/3] Installing FreeRDP 3 build dependencies..."
sudo apt-get update
sudo apt-get install -y \
    git cmake ninja-build pkg-config build-essential \
    libssl-dev zlib1g-dev libcjson-dev libicu-dev \
    libavcodec-dev libavutil-dev libswscale-dev libswresample-dev \
    libxkbcommon-dev libx11-dev libxext-dev libxdamage-dev libxfixes-dev libxtst-dev \
    libx264-dev

echo "[2/3] Fetching FreeRDP 3..."
mkdir -p "$ROOT_DIR/third_party"
if [[ ! -d "$SRC_DIR/.git" ]]; then
    git clone --depth 1 https://github.com/FreeRDP/FreeRDP.git "$SRC_DIR"
else
    git -C "$SRC_DIR" pull --ff-only
fi

echo "[3/3] Building & installing FreeRDP 3 (lean server build) into $INSTALL_DIR..."
cmake -S "$SRC_DIR" -B "$BUILD_DIR" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$INSTALL_DIR" \
    -DWITH_SERVER=ON \
    -DWITH_CLIENT=OFF \
    -DWITH_CLIENT_COMMON=OFF \
    -DWITH_FUSE=OFF \
    -DWITH_SHADOW=OFF \
    -DWITH_PROXY=OFF \
    -DWITH_SAMPLE=OFF \
    -DWITH_MANPAGES=OFF \
    -DWITH_FFMPEG=ON \
    -DWITH_X264=ON \
    -DWITH_CUPS=OFF \
    -DWITH_PULSE=OFF \
    -DWITH_ALSA=OFF \
    -DWITH_WAYLAND=OFF \
    -DWITH_X11=OFF \
    -DWITH_PKCS11=OFF \
    -DWITH_KRB5=OFF \
    -DWITH_INTERNAL_MD4=ON \
    -DWITH_INTERNAL_RC4=ON \
    -DWITH_SWSCALE=ON

cmake --build "$BUILD_DIR" -j"$(nproc)"
cmake --install "$BUILD_DIR"

echo "FreeRDP 3 installed to $INSTALL_DIR"
