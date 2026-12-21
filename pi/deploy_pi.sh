#!/usr/bin/env bash
# =============== DEPLOY TO THE RASPBERRY PI ===============
# Run on your PC (Git Bash). Uses ../pi-ssh.sh for everything that touches the Pi, so it
# goes to the same Pi, user and SSH key as your normal connection:
#   1. pi-ssh.sh check / run   is the Pi reachable?
#   2. pi-ssh.sh send          copy only the files the telemetry server needs
#   3. pi-ssh.sh run           run setup_pi.sh there (Node.js + packages)
#   4. pi-ssh.sh run           install_service.sh: start at every boot, restart now with the new code
#
#   NO_SERVICE=1 ./deploy_pi.sh ...       skip step 4 (start by hand with start_telemetry.sh)
#   ./deploy_pi.sh                        -> into ~/rocket-telemetry on the Pi
#   ./deploy_pi.sh ground                 -> into ~/ground instead
#   PI_HOST=192.168.1.50 ./deploy_pi.sh   same overrides as pi-ssh.sh (PI_HOST, PI_USER, PI_PORT)
#
# Running it again updates the code; telemetry-log.csv and telemetry.env on the Pi are kept.
# Uses one SSH connection per step: set up key login first (./pi-ssh.sh setup) or you are
# asked for the password every time.

set -euo pipefail

APP_DIR="${1:-rocket-telemetry}"   # relative to the Pi user's home folder

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
PI_SSH="$ROOT/pi-ssh.sh"

die() { echo "error: $*" >&2; exit 1; }
pi() { bash "$PI_SSH" "$@"; }

[[ -f "$PI_SSH" ]] || die "$PI_SSH not found"

# local file -> folder inside APP_DIR on the Pi
FILES=(
  "$ROOT/ground_server.js|"               # ground control monitor (telemetry + ESP-NOW + arming)
  "$ROOT/public/ground.html|public"
  "$ROOT/station_server.js|"              # public read-only phone page
  "$ROOT/public/station.html|public"
  "$ROOT/public/cyber.css|public"         # shared look of both pages
  "$ROOT/public/cyber.js|public"
  "$HERE/package.json|"
  "$HERE/setup_pi.sh|"
  "$HERE/start_telemetry.sh|"
  "$HERE/install_service.sh|"             # start automatically at boot
  "$HERE/start_browser.sh|"               # Firefox full screen on the Pi's own screen
)
# replaced by ground_server.js / ground.html - removed from the Pi so nothing old is started by mistake
OLD_FILES="telemetry_server.js rssi_server.js public/telemetry.html public/rssi.html tunnel.sh"
for entry in "${FILES[@]}"; do
  [[ -f "${entry%%|*}" ]] || die "missing ${entry%%|*}"
done

echo "==> Checking the Pi"
pi check
pi run true >/dev/null || die "can't run commands on the Pi - see the check above"

echo "==> Copying files to ~/$APP_DIR on the Pi"
pi run "mkdir -p '$APP_DIR/public'"
for entry in "${FILES[@]}"; do
  local_file="${entry%%|*}"
  remote_dir="$APP_DIR/${entry#*|}"
  echo "    $(basename "$local_file") -> $remote_dir"
  pi send "$local_file" "${remote_dir%/}/"
done
pi run "cd '$APP_DIR' && rm -f $OLD_FILES"
# Windows line endings would break the scripts on the Pi
pi run "sed -i 's/\r\$//' '$APP_DIR'/*.sh && chmod +x '$APP_DIR'/*.sh"

echo "==> Setting up the Pi"
# with a terminal: on a fresh SD card sudo asks for the Pi's password here
pi runt "cd '$APP_DIR' && bash setup_pi.sh"

if [[ -z "${NO_SERVICE:-}" ]]; then
  echo "==> Autostart: install / restart the 'rocket' service"
  # a copy started by hand would hold the ports; the service takes over
  pi runt "pkill -u \"\$(id -un)\" -f 'node (ground|station)_server.js' 2>/dev/null; cd '$APP_DIR' && bash install_service.sh"
  echo
  echo "Done. The servers run now and start by themselves at every boot of the Pi."
  echo "On the Pi:  systemctl status rocket  |  journalctl -u rocket -f  |  sudo systemctl restart rocket"
else
  echo
  echo "Done. Start the servers on the Pi:  ~/$APP_DIR/start_telemetry.sh --all"
fi
echo "  ground control :3000 (this Pi), phone page :10000"
echo "SSH tunnel from this PC (uses the 'rocketpi' shortcut from ./pi-ssh.sh setup):"
echo "  ssh -L 3000:localhost:3000 rocketpi      then open http://localhost:3000 here"
