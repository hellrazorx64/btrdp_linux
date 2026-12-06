# LinuxRDP

A modern, desktop-agnostic Linux RDP server built on **FreeRDP 3 (`MS-RDPEGFX`)**, **X11 `MIT-SHM` + `XDamage`**, and **adaptive hybrid encoding** — designed to work natively with **Windows 11 Remote Desktop (`mstsc.exe`)** without requiring a GPU.

## Features
- **Native Windows 11 RDP (`MS-RDPEGFX`)**: Works out of the box with `mstsc.exe` (no third-party client needed).
- **Hybrid Desktop Reconstruction & Streaming Detection**:
  - **`STATIC_CRISP` (4:4:4 lossless RGB tiles)**: Razor-sharp text and UI with zero 4:2:0 chroma blur.
  - **`STREAMING_FLUID` (full-range BT.709 H.264 `AVC420`)**: Automatically engages on sustained full-window motion (dragging windows, scrolling, video) for smooth 30–60 FPS fluidity.
  - **`RECONSTRUCTING` (4:4:4 settle pass)**: ~350 ms after motion stops, snaps the screen back to pixel-perfect sharpness.
  - **Congestion control**: Adapts FPS and QP using `MS-RDPEGFX` `FrameAcknowledge` RTT and in-flight frame depth.
- **Dynamic & Multi-Monitor Resize (`DISP`)**: Supports up to 16 monitors and live window/fullscreen resizing.
- **Bi-directional Clipboard (`CLIPRDR`)**: UTF-8 / UTF-16 text copy & paste between Windows and Linux (`xsel`).
- **Live Audio (`RDPSND`)**: 44.1 kHz 16-bit stereo PCM streaming from PulseAudio/PipeWire (`parec`).
- **Desktop-Agnostic**: Works with **XFCE**, **KDE Plasma (X11)**, MATE, Cinnamon, or whatever default X11 desktop is installed (`/etc/X11/Xsession`).

---

## Quick Start (One-Script Install)

On any Debian 12 / Ubuntu machine, copy this folder and run:

```bash
cd linuxrdp
./install.sh
```

`install.sh` automatically:
1. Builds **FreeRDP 3** locally in `third_party/freerdp3-install` (skipped if already built).
2. Compiles `linuxrdp` (`build/linuxrdp`).
3. Installs the FreeRDP 3 shared libraries to `/usr/local/lib/linuxrdp/` (so you can delete the source folder afterward).
4. Installs `/usr/local/bin/linuxrdp`, `/etc/linuxrdp/linuxrdp.conf` (defaulting to standard RDP port **`3389`**), TLS certificates, and enables `linuxrdp.service` on boot (disabling `xrdp` if it was holding port `3389`).

Connect from Windows:
```powershell
mstsc /v:<linux-ip>
```

---

## Side-by-Side Testing (Without Touching `xrdp`)

To test `linuxrdp` on port `3390` against an already-running X11 session without installing the service:

```bash
./scripts/build_freerdp3.sh
cmake -B build -G Ninja && cmake --build build
./scripts/generate_certs.sh <linux-ip>
./build/linuxrdp --port 3390 --display "$DISPLAY"
```

Connect from Windows:
```powershell
mstsc /v:<linux-ip>:3390
```

---

## Configuration

Edit `/etc/linuxrdp/linuxrdp.conf` (or pass `--config <path>`):

```ini
bind=0.0.0.0
port=3389

# "auto" spawns a managed virtual X11 display (Xvfb), or set ":10" to attach to an existing one.
display=auto

# Desktop session:
#   auto             -> ~/.xsession or /etc/X11/Xsession (default system desktop)
#   xfce4-session    -> XFCE
#   startplasma-x11  -> KDE Plasma (X11)
session=auto

width=1920
height=1080

cert=/etc/linuxrdp/certs/server.crt
key=/etc/linuxrdp/certs/server.key

# Adaptive streaming & desktop reconstruction tuning
max_fps=60
streaming_threshold=0.25
reconstruct_ms=350
```

Apply changes:
```bash
sudo systemctl restart linuxrdp
```

---

## TLS Certificates (Eliminate Windows Warning)

### Option A: Built-in Local Root CA (Recommended)
Generate a local Root CA + SAN-signed server certificate (automatically includes your hostname and IPs; you can also pass extra IPs/hostnames):

```bash
./scripts/generate_certs.sh <linux-ip>
```

Install `certs/linuxrdp-ca.crt` **once** on Windows (Admin PowerShell):
```powershell
Import-Certificate -FilePath linuxrdp-ca.crt -CertStoreLocation Cert:\LocalMachine\Root
```
*(Or double-click `linuxrdp-ca.crt` → Install Certificate → Local Machine → Trusted Root Certification Authorities.)*

If using the `systemd` service, copy the generated server cert/key into place and restart:
```bash
sudo cp certs/server.crt certs/server.key /etc/linuxrdp/certs/
sudo systemctl restart linuxrdp
```

### Option B: Bring Your Own Certificate
Point `cert=` and `key=` in `/etc/linuxrdp/linuxrdp.conf` (or `--cert` / `--key` on the CLI) to any PEM certificate/fullchain and private key, then restart `linuxrdp`.

---

## Windows `mstsc.exe` Tips
- **Forward `Alt+Tab`, `Win+...`, and system shortcuts**: In `mstsc.exe` → **Show Options → Local Resources → Keyboard** → set **Apply Windows key combinations** to **On the remote computer** (or **Only when using the full screen**).
- **Multi-monitor fullscreen**: Enable **Use all my monitors for the remote session** under the **Display** tab.

---

## Project Layout
- `install.sh` — One-shot build & service installer
- `scripts/build_freerdp3.sh` — Lean server-only FreeRDP 3 builder
- `scripts/generate_certs.sh` — Local Root CA + SAN server cert generator
- `scripts/install_service.sh` — `systemd` service & `/etc/linuxrdp` installer
- `config/linuxrdp.conf` & `config/linuxrdp.service` — Default config & service unit
- `src/capture/` — X11 `MIT-SHM` + `XDamage` + tile-diff fallback capture
- `src/pipeline/` — Streaming detection & desktop reconstruction state machine
- `src/encoder/` — Full-range BT.709 `libx264` zerolatency encoder
- `src/channels/` — `CLIPRDR` clipboard & `RDPSND` audio forwarding
- `src/session/` — Desktop-agnostic `Xvfb` + X11 session launcher
- `src/rdp/` — FreeRDP 3 `MS-RDPEGFX` & `DISP` server
