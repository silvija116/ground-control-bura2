#!/usr/bin/env bash
# =============== START THE GROUND STATION SERVERS ===============
# Runs on the Raspberry Pi.
#
#   ./start_telemetry.sh             ground control monitor   ground_server.js   http://localhost:3000
#                                    (CATS radio module on the UART + ESP-NOW station #1, both CSV logs)
#   ./start_telemetry.sh --station   public phone page        station_server.js  http://localhost:10000
#   ./start_telemetry.sh --all       ground control in the background (logs in logs/), plus the
#                                    phone page if PHONE_PAGE=1 in telemetry.env; Ctrl+C stops them
#   add --lan                        the pages open from every computer on the network as
#                                    http://<pi-address>:<port>; without it only this Pi (or a PC through
#                                    ssh -L 3000:localhost:3000 <user>@<pi>).
#
# Settings in telemetry.env next to this script (kept between deploys), for example:
#   ESPNOW_PORT=/dev/serial/by-id/usb-...    ESP-NOW station board (#1)
#   TLM_LINK_PHRASE=...                      CATS link phrase, exactly as set on the flight computer
#   TLM_PORT=/dev/ttyAMA0                    CATS radio module UART (default: Pi GPIO 14/15 UART;
#                                            /dev/serial/by-id/... for a USB-UART adapter)
#   TLM_MODE=0                               0 = unidirectional, 1 = bidirectional (CATS testing mode)
#   TLM_SOURCE=cats-gs                       telemetry from an official CATS Ground Station on USB instead
#                                            (then TLM_PORT=/dev/serial/by-id/<Ground Station>; its link
#                                            phrase is set on the Ground Station, TLM_LINK_PHRASE is not used)
#   GROUND_WEB_PORT=3000                     controller monitor port
#   PHONE_PAGE=1                             also run the phone page with --all (default: off)
#   GROUND_LAN=1                             controller page also from other computers on the network
#                                            (default: only on this Pi)
#   STATION_WEB_PORT=10000                   phone page port (default 10000)
#   STATION_HOST=127.0.0.1                   phone page on this Pi only (default 0.0.0.0: every interface,
#                                            so the WireGuard proxy reaches it; the controller stays local)
#   STATION_PASSWORD=launch2026              phones must type this password (unset = open page)
#   STATION_PATH=/live/                      phone page served from a folder (default: root)

set -euo pipefail
cd "$(dirname "$(readlink -f "$0")")"
ME="${USER:-$(id -un)}"

# right after setup_pi.sh the dialout group (serial ports) is not active in this login yet
if ! id -nG | grep -qw dialout && id -nG "$ME" | grep -qw dialout; then
  exec sg dialout -c "$(printf '%q ' "$(readlink -f "$0")" "$@")"
fi

[[ -f telemetry.env ]] && source telemetry.env
export STATION_PASSWORD="${STATION_PASSWORD:-}"   # passed through the environment (may contain spaces)
export STATION_PATH="${STATION_PATH:-}"
export TLM_LINK_PHRASE="${TLM_LINK_PHRASE:-}" TLM_MODE="${TLM_MODE:-0}"   # read by ground_server.js
# spelling doesn't matter: cats-gs, cats_gs, CATS_GS, gs ... all mean the official CATS Ground Station
TLM_SOURCE="$(printf '%s' "${TLM_SOURCE:-module}" | tr 'A-Z_ ' 'a-z--')"
case "$TLM_SOURCE" in
  cats-gs|catsgs|gs|ground-station|groundstation) TLM_SOURCE=cats-gs ;;
  module) ;;
  *) echo "Warning: TLM_SOURCE=$TLM_SOURCE is unknown - using the radio module (cats-gs = CATS Ground Station)" >&2
     TLM_SOURCE=module ;;
esac
# leftovers from older versions that nothing reads any more
[[ -n "${TLM_WEB_PORT:-}" ]] && echo "Note: TLM_WEB_PORT in telemetry.env is no longer used (phone page: STATION_WEB_PORT, default 10000)" >&2

MODE=ground
# GROUND_LAN=1 in telemetry.env: the controller page opens from other computers on the network
# (http://<pi-address>:3000), like --lan but kept across deploys. It is display only.
HOST=127.0.0.1
[[ "${GROUND_LAN:-0}" == 1 ]] && HOST=0.0.0.0
for arg in "$@"; do
  case "$arg" in
    --lan) HOST=0.0.0.0 ;;
    --station) MODE=station ;;
    --all) MODE=all ;;
    *) echo "unknown option '$arg' (use --station, --all and/or --lan)" >&2; exit 1 ;;
  esac
done

GROUND_WEB="${GROUND_WEB_PORT:-3000}"
STATION_WEB="${STATION_WEB_PORT:-10000}"
# the read-only phone page listens on every interface (WireGuard proxy, LAN) unless STATION_HOST says
# otherwise; the ground control page with its DISARM buttons stays on this Pi unless --lan is given
STATION_BIND="${STATION_HOST:-0.0.0.0}"
# --all starts the phone page (station_server.js) only with PHONE_PAGE=1 in telemetry.env
PHONE_PAGE="${PHONE_PAGE:-0}"

[[ -d node_modules ]] || { echo "Packages missing, run ./setup_pi.sh first" >&2; exit 1; }

# ---------- helpers ----------
serial_devices() {
  for p in /dev/serial/by-id/* /dev/ttyACM* /dev/ttyUSB*; do
    [[ -e "$p" ]] && echo "$p"
  done
  return 0
}

# pick_port <configured port> <port to avoid>: the configured one, else the first other device, else nothing
pick_port() {
  local wanted="$1" avoid="$2" p
  if [[ -n "$wanted" ]]; then echo "$wanted"; return; fi
  while read -r p; do
    [[ -n "$avoid" && "$(readlink -f "$p")" == "$(readlink -f "$avoid")" ]] && continue
    echo "$p"
    return
  done < <(serial_devices)
  return 0
}

same_device() { [[ -n "$1" && -n "$2" && "$(readlink -f "$1")" == "$(readlink -f "$2")" ]]; }

# ESP32-S2/S3/C3 on their own USB port show up as ttyACM (1), boards with a USB-serial chip as ttyUSB (0)
native_usb() { [[ "$(readlink -f "$1")" == /dev/ttyUSB* ]] && echo 0 || echo 1; }

NO_BOARD=/dev/no-board-plugged-in   # the server keeps retrying until the setting is fixed

port_free() {
  if command -v ss >/dev/null && ss -Hltn "sport = :$1" | grep -q .; then
    echo "Port $1 is already in use:" >&2
    ss -Hltnp "sport = :$1" >&2 || true
    echo "Stop the old server with:  pkill -f '_server.js'   then start again." >&2
    exit 1
  fi
}

page() {   # page <port> <host it listens on>
  if [[ "$2" == 127.0.0.1 ]]; then echo "http://localhost:$1"
  else echo "http://$(hostname -I | awk '{print $1}'):$1"; fi
}

check_files() {
  for f in "$@"; do [[ -f "$f" ]] || { echo "$f missing, run deploy_pi.sh on the PC again" >&2; exit 1; }; done
}

# each board belongs to exactly one place: two programs on one serial port garble each other
resolve_boards() {
  if [[ "$TLM_SOURCE" == cats-gs ]]; then
    # official CATS Ground Station on USB: the configured port, else the first USB device that isn't #1
    tlm_dev="$(pick_port "${TLM_PORT:-}" "${ESPNOW_PORT:-}")"
    [[ -n "$tlm_dev" ]] || echo "Warning: no CATS Ground Station found on USB - plug it in (the server keeps retrying)" >&2
    if [[ -z "${TLM_PORT:-}" && -z "${ESPNOW_PORT:-}" ]] && (( $(serial_devices | grep -c by-id || true) > 1 )); then
      echo "Several USB serial devices: set TLM_PORT (Ground Station) and ESPNOW_PORT (#1) in telemetry.env" >&2
    fi
  else
    # the CATS radio module sits on a UART (default the Pi's GPIO UART), never auto-picked from USB
    tlm_dev="${TLM_PORT:-/dev/ttyAMA0}"
    [[ -e "$tlm_dev" ]] || echo "Warning: $tlm_dev does not exist - is the UART enabled (setup_pi.sh, then reboot)?" >&2
    [[ -n "$TLM_LINK_PHRASE" ]] || echo "Warning: TLM_LINK_PHRASE is not set in telemetry.env - no telemetry will be received" >&2
  fi
  # #1 is the ESP32 on USB: the configured one, else the first USB serial device that isn't the telemetry one
  esp_dev="$(pick_port "${ESPNOW_PORT:-}" "$tlm_dev")"
  if same_device "$tlm_dev" "$esp_dev"; then
    echo "TLM_PORT and ESPNOW_PORT point to the same device ($tlm_dev) - fix telemetry.env" >&2
    exit 1
  fi
  return 0
}

# environment for each server (values never contain spaces)
ground_env() {
  local t="${tlm_dev:-$NO_BOARD}" e="${esp_dev:-$NO_BOARD}"
  echo "TLM_SOURCE=$TLM_SOURCE TLM_PORT=$t" \
       "ESP_PORT=$e ESP_NATIVE_USB=${ESPNOW_NATIVE_USB:-$(native_usb "$e")}" \
       "GROUND_HOST=$HOST GROUND_WEB_PORT=$GROUND_WEB"
}
station_env() {
  echo "WEB_HOST=$STATION_BIND STATION_PORT=$STATION_WEB STATION_SOURCES=http://127.0.0.1:$GROUND_WEB"
}

show_boards() {
  if [[ "$TLM_SOURCE" == cats-gs ]]; then
    echo "CATS Ground Station (USB):   ${tlm_dev:-not plugged in}"
  else
    echo "CATS radio module (UART):    $tlm_dev${TLM_LINK_PHRASE:+  (link phrase set)}"
  fi
  echo "ESP-NOW station board (#1):  ${esp_dev:-not plugged in (set ESPNOW_PORT in telemetry.env when it is)}"
}

# ---------- one server in the foreground ----------
case "$MODE" in
  ground)
    check_files ground_server.js public/ground.html
    resolve_boards
    port_free "$GROUND_WEB"
    show_boards
    echo "Ground control: $(page "$GROUND_WEB" "$HOST")"
    # shellcheck disable=SC2046
    exec env $(ground_env) node ground_server.js
    ;;
  station)
    check_files station_server.js public/station.html
    port_free "$STATION_WEB"
    echo "Phone page (read-only, reads ground control on port $GROUND_WEB)${STATION_PASSWORD:+, password protected}"
    echo "Page: $(page "$STATION_WEB" "$STATION_BIND")${STATION_PATH:+ under $STATION_PATH}"
    # shellcheck disable=SC2046
    exec env $(station_env) node station_server.js
    ;;
esac

# ---------- --all: ground control, plus the phone page if PHONE_PAGE=1, in the background ----------
check_files ground_server.js public/ground.html
[[ "$PHONE_PAGE" == 1 ]] && check_files station_server.js public/station.html
resolve_boards
port_free "$GROUND_WEB"
[[ "$PHONE_PAGE" == 1 ]] && port_free "$STATION_WEB"
mkdir -p logs
pids=()
start_bg() {   # start_bg <name> <script> <env line>
  # shellcheck disable=SC2086
  env $3 node "$2" >> "logs/$1.log" 2>&1 &
  pids+=("$!")
  echo "  $1: pid $!, log logs/$1.log"
}
stop_all() {
  echo
  echo "Stopping..."
  kill "${pids[@]}" 2>/dev/null || true
  wait 2>/dev/null || true
  exit 0
}
trap stop_all INT TERM

show_boards
echo "Starting:"
start_bg ground ground_server.js "$(ground_env)"
if [[ "$PHONE_PAGE" == 1 ]]; then
  sleep 1
  start_bg station station_server.js "$(station_env)"
fi
echo "Pages:"
echo "  ground control  $(page "$GROUND_WEB" "$HOST")"
if [[ "$PHONE_PAGE" == 1 ]]; then
  echo "  phones          $(page "$STATION_WEB" "$STATION_BIND")${STATION_PATH:+ under $STATION_PATH}${STATION_PASSWORD:+  (password protected)}   (read-only)"
else
  echo "  phone page      off (PHONE_PAGE=1 in telemetry.env turns it on)"
fi
echo "Follow the logs with:  tail -f logs/*.log      Stop everything with Ctrl+C"

# if one server dies, say so (the other keeps running)
while (( ${#pids[@]} > 0 )); do
  wait -n "${pids[@]}" 2>/dev/null || true
  for i in "${!pids[@]}"; do
    if ! kill -0 "${pids[$i]}" 2>/dev/null; then
      echo "A server stopped (pid ${pids[$i]}); see logs/. The other keeps running."
      unset 'pids[i]'
    fi
  done
done
exit 1
