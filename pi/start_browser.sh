#!/usr/bin/env bash
# =============== GROUND CONTROL SCREEN ===============
# Runs on the Raspberry Pi desktop. Waits until the ground server answers, opens Firefox with
# the controller (and the phone page in tab 2 if PHONE_PAGE=1), then presses F11 for full screen.
#
#   ./start_browser.sh            open it now
#   ./start_browser.sh install    open it automatically after every boot / desktop login
#   ./start_browser.sh remove     stop opening it automatically
#
# In Firefox: Alt+1 / Alt+2 switch tabs, F11 leaves / enters full screen.
# Pressing F11 needs wtype (Wayland, Raspberry Pi OS on a Pi 5) or xdotool (X11): setup_pi.sh installs both.

set -euo pipefail
cd "$(dirname "$(readlink -f "$0")")"
[[ -f telemetry.env ]] && source telemetry.env

GROUND_URL="http://localhost:${GROUND_WEB_PORT:-3000}"
STATION_URL="http://localhost:${STATION_WEB_PORT:-10000}${STATION_PATH:-/}"
SELF="$(readlink -f "$0")"
DESKTOP_FILE="$HOME/.config/autostart/rocket-screen.desktop"
WINDOW_WAIT_S=10   # a Pi needs a few seconds until Firefox shows its window

press_f11() {
  if [[ "${XDG_SESSION_TYPE:-}" == wayland ]] && command -v wtype > /dev/null; then
    wtype -k F11
  elif command -v xdotool > /dev/null && [[ -n "${DISPLAY:-}" ]]; then
    xdotool search --sync --onlyvisible --class firefox windowactivate --sync key F11
  else
    echo "Can't press F11 by itself: install wtype (Wayland) or xdotool (X11): sudo apt install -y wtype xdotool" >&2
  fi
}

case "${1:-open}" in
  open)
    echo "Waiting for the ground server at $GROUND_URL ..."
    for _ in $(seq 1 120); do
      curl -s -o /dev/null "$GROUND_URL" && break
      sleep 1
    done
    # the phone page only when it runs (PHONE_PAGE=1 in telemetry.env)
    if [[ "${PHONE_PAGE:-0}" == 1 ]]; then firefox "$GROUND_URL" "$STATION_URL" &
    else firefox "$GROUND_URL" &
    fi
    sleep "$WINDOW_WAIT_S"
    press_f11
    wait
    ;;

  install)
    chmod +x "$SELF"
    mkdir -p "$(dirname "$DESKTOP_FILE")"
    cat > "$DESKTOP_FILE" <<EOF
[Desktop Entry]
Type=Application
Name=Rocket ground control screen
Comment=Firefox full screen with the controller and the phone page
Exec=$SELF
X-GNOME-Autostart-enabled=true
EOF
    echo "Installed $DESKTOP_FILE - Firefox opens full screen after every boot."
    echo "Remove with: $SELF remove"
    ;;

  remove)
    rm -f "$DESKTOP_FILE"
    echo "Autostart removed."
    ;;

  *) echo "usage: $0 [open|install|remove]" >&2; exit 1 ;;
esac
