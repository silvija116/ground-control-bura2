#!/usr/bin/env bash
# =============== RASPBERRY PI SETUP ===============
# Runs on the Raspberry Pi 5 (deploy_pi.sh starts it over SSH; you can also run it by hand).
# Installs Node.js and the telemetry server's packages and gives this user access to
# the USB serial ports. Safe to run again.

set -euo pipefail
cd "$(dirname "$(readlink -f "$0")")"
ME="${USER:-$(id -un)}"

NODE_MAJOR=22          # NodeSource release line to install if Node.js is missing or too old
NODE_MIN=18            # oldest Node.js the server works with

# deploy_pi.sh runs this without a terminal, so sudo can't ask for a password there
# (Raspberry Pi OS normally lets the first user use sudo without one)
if ! sudo -n true 2>/dev/null && [[ ! -t 0 ]]; then
  echo "error: sudo needs a password and there is no terminal to type it in." >&2
  echo "Log in with ./pi-ssh.sh and run:  bash $(pwd)/setup_pi.sh" >&2
  exit 1
fi

echo "==> System packages"
sudo apt-get update
# build tools only matter if serialport has no prebuilt binary for this system
sudo apt-get install -y ca-certificates curl gnupg build-essential python3
# start_browser.sh presses F11 in Firefox: wtype on Wayland (Pi 5 desktop), xdotool on X11
sudo apt-get install -y wtype xdotool || echo "    (wtype/xdotool not installed - start_browser.sh can't press F11 by itself)"

node_major() { node -p 'process.versions.node.split(".")[0]' 2>/dev/null || echo 0; }

if ! command -v node >/dev/null || (( $(node_major) < NODE_MIN )); then
  ARCH="$(dpkg --print-architecture)"
  if [[ "$ARCH" == arm64 || "$ARCH" == amd64 ]]; then
    echo "==> Installing Node.js $NODE_MAJOR from NodeSource"
    curl -fsSL "https://deb.nodesource.com/setup_${NODE_MAJOR}.x" | sudo -E bash -
    sudo apt-get install -y nodejs
  else
    # NodeSource has no 32-bit (armhf) builds: use the OS's own Node.js (Debian trixie: 20.x)
    echo "==> 32-bit system ($ARCH): installing Node.js and npm from the Raspberry Pi OS packages"
    sudo rm -f /etc/apt/sources.list.d/nodesource.list /etc/apt/sources.list.d/nodesource.sources
    sudo apt-get update
    sudo apt-get install -y nodejs npm
  fi
fi
if (( $(node_major) < NODE_MIN )); then
  echo "error: Node.js $(node -v 2>/dev/null || echo missing) is too old, the server needs $NODE_MIN or newer." >&2
  echo "Install the 64-bit Raspberry Pi OS (Raspberry Pi Imager) and run this again." >&2
  exit 1
fi
echo "    node $(node -v), npm $(npm -v)"

echo "==> Server packages (serialport, socket.io, chart.js)"
npm install --omit=dev --no-audit --no-fund

chmod +x start_telemetry.sh setup_pi.sh

# serial ports (/dev/ttyACM*, /dev/ttyUSB*) belong to the dialout group
if ! id -nG "$ME" | grep -qw dialout; then
  echo "==> Adding $ME to the dialout group (serial port access)"
  sudo usermod -aG dialout "$ME"
  echo "    Takes effect at the next login; start_telemetry.sh works around it until then."
fi

# CATS radio module on the GPIO UART (pin 8 = GPIO 14 TX, pin 10 = GPIO 15 RX) -> /dev/ttyAMA0 on a Pi 5
REBOOT=0
CONFIG=/boot/firmware/config.txt
[[ -f "$CONFIG" ]] || CONFIG=/boot/config.txt
if [[ -f "$CONFIG" ]] && ! grep -qE '^[[:space:]]*dtparam=uart0=on' "$CONFIG"; then
  echo "==> Enabling the GPIO UART for the radio module (dtparam=uart0=on in $CONFIG)"
  sudo cp "$CONFIG" "$CONFIG.bak-rocket-telemetry"
  echo 'dtparam=uart0=on' | sudo tee -a "$CONFIG" >/dev/null
  REBOOT=1
fi
# a login console on that UART would talk over the radio module's data
CMDLINE="$(dirname "$CONFIG")/cmdline.txt"
if [[ -f "$CMDLINE" ]] && { grep -q 'console=ttyAMA0' "$CMDLINE" ||
     { grep -q 'console=serial0' "$CMDLINE" && [[ "$(readlink -f /dev/serial0 2>/dev/null)" == /dev/ttyAMA0 ]]; }; }; then
  echo "==> Turning off the serial login console on the radio module's UART"
  sudo cp "$CMDLINE" "$CMDLINE.bak-rocket-telemetry"
  sudo sed -i -E 's/ ?console=(ttyAMA0|serial0),[0-9]+//g' "$CMDLINE"
  REBOOT=1
fi

echo
(( REBOOT )) && echo "*** Reboot the Pi once (sudo reboot) so the radio module's UART appears as /dev/ttyAMA0 ***"
echo "==> Setup finished in $(pwd)"
echo "Start the server:  $(pwd)/start_telemetry.sh"
echo "USB serial devices right now:"
ls -l /dev/serial/by-id/ 2>/dev/null || echo "    none plugged in"
