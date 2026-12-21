#!/usr/bin/env bash
# =============== START AUTOMATICALLY AT BOOT ===============
# Runs on the Raspberry Pi (deploy_pi.sh runs it after every deploy). Installs the systemd
# service "rocket", which starts  start_telemetry.sh --all  at every boot (ground control +
# phone page) and starts it again 5 s after a crash. Running it again updates and restarts it.
#
#   ./install_service.sh            install / update, and (re)start now
#   ./install_service.sh remove     stop it and remove the autostart
#   ROCKET_ARGS="--all --lan" ./install_service.sh    other start_telemetry.sh options
#
# Afterwards:
#   systemctl status rocket            is it running?
#   journalctl -u rocket -f            live output of the start script
#   tail -f logs/*.log                 the servers' logs (in this folder)
#   sudo systemctl restart rocket      restart (e.g. after editing telemetry.env)
#   sudo systemctl stop rocket         stop until the next boot

set -euo pipefail
cd "$(dirname "$(readlink -f "$0")")"

NAME=rocket
UNIT="/etc/systemd/system/$NAME.service"
DIR="$(pwd)"
ME="${USER:-$(id -un)}"
ARGS="${ROCKET_ARGS:---all}"

case "${1:-install}" in
  install)
    chmod +x start_telemetry.sh
    echo "==> Installing $UNIT (user $ME, $DIR/start_telemetry.sh $ARGS)"
    sudo tee "$UNIT" > /dev/null <<EOF
[Unit]
Description=Rocket ground station (ground control; phone page with PHONE_PAGE=1)
# after the network and the WireGuard tunnel, if there is one
After=network-online.target wg-quick@wg0.service
Wants=network-online.target

[Service]
User=$ME
WorkingDirectory=$DIR
ExecStart=$DIR/start_telemetry.sh $ARGS
Restart=on-failure
RestartSec=5

[Install]
WantedBy=multi-user.target
EOF
    sudo systemctl daemon-reload
    sudo systemctl enable "$NAME" > /dev/null 2>&1
    sudo systemctl restart "$NAME"
    sleep 3
    if systemctl is-active --quiet "$NAME"; then
      echo "==> Running, and starts at every boot. Output so far:"
      journalctl -u "$NAME" -n 12 --no-pager -o cat || true
    else
      echo "==> The service did not stay up. Its output:" >&2
      journalctl -u "$NAME" -n 20 --no-pager -o cat >&2 || true
      echo "Fix the problem (often telemetry.env, or a server still started by hand:" >&2
      echo "  pkill -f '_server.js'), then:  sudo systemctl restart $NAME" >&2
      exit 1
    fi
    ;;

  remove)
    sudo systemctl disable --now "$NAME" 2>/dev/null || true
    sudo rm -f "$UNIT"
    sudo systemctl daemon-reload
    echo "Autostart removed. Start by hand with: $DIR/start_telemetry.sh --all"
    ;;

  *) echo "usage: $0 [install|remove]" >&2; exit 1 ;;
esac
