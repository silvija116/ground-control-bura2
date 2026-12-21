# Bura II ground station: operations guide

How the arming system, ground station and telemetry work as they are flashed now, how to use
them, and what to watch out for. Read together with `RISK_ASSESSMENT.md`.

## 1. The parts

| Part | Hardware | Software | Job |
|---|---|---|---|
| **#1** (ground station link) | ESP32 DevKit, CP2102 USB, MAC `1C:C3:AB:B8:0D:28` | `gs_node1_station.ino` | Reads the switches, sends commands to the rocket over ESP-NOW, reports everything to the Pi over USB. No LEDs. |
| **Rocket ESP32** | ESP32-U (external antenna), MAC `88:13:BF:01:55:10` | `gs_node2_rocket.ino` | Drives the 3 arming PCBs (ARM + DISARM + ENABLE outputs). PCB 1 powers the cameras, PCB 2 the CATS telemetry. |
| **Raspberry Pi 5** | user `bura2`, folder `~/rocket-telemetry` | `ground_server.js`, service `rocket` | Ground control page on port 3000, CSV logs. |
| **CATS Vega** + **CATS Ground Station** | Vega in the rocket, Ground Station on the Pi's USB | CATS firmware (Ground Station 1.3.3) | Flight telemetry: state, altitude, velocity, battery, GPS. |

Radio: ESP-NOW, **Long Range mode**, channel 1, encrypted. #1 transmits at 13 dBm, the rocket at full power.

## 2. The switches on #1

A switch is ON when it connects its pin to GND. Every change of position gives **one short beep**.

| Switch | Pin | Flipped ON | Flipped OFF |
|---|---|---|---|
| **ENABLE** | 32 | rocket enabled: arming becomes possible | **disarms all PCBs** and disables |
| **ARM 1 / 2 / 3** | 25 / 26 / 27 | arms that PCB (refused while ENABLE is OFF) | nothing |
| **DISARM 1 / 2 / 3** | 18 / 19 / 21 | disarms that PCB (**ignored while SILENT is ON**) | nothing |
| **SILENT** | 33 | quiet mode: the rocket stops transmitting so CATS has the band. Only accepted when ENABLE is ON, the link is up and **all 3 PCBs are armed**. | normal radio traffic again (after 300 ms, see below) |

Rules:
- **A command is sent once, at the flip.** If the rocket doesn't confirm, #1 repeats it up to 5 times (200 ms apart), then reports `NO_REPLY`.
- **Positions at power-up send nothing.** Only ENABLE's position reaches the rocket, through the heartbeat.
- **Heartbeat:** while any switch is ON or the Pi is connected (and not in quiet mode), #1 sends a heartbeat 4 times a second. It carries ENABLE's position: when the link comes back, the rocket follows #1's ENABLE switch again (ENABLE OFF on #1 then disarms all).
- **While SILENT is ON, nothing can be disarmed.** ENABLE is locked and the DISARM switches are ignored (the log says so); the rocket also refuses DISARM and ENABLE OFF in quiet mode. When SILENT goes OFF, ENABLE follows its switch again (an ENABLE OFF made in the meantime disarms at that moment); a DISARM switch has to be flipped again.
- **SILENT OFF waits 300 ms.** If other switches went OFF at the same time, #1 treats it as a lost switch ground: it ignores it, the rocket stays quiet and armed, and the log says so. SILENT OFF works again once the switches read normally.

## 3. The rocket ESP32

| Output | Pins | Meaning |
|---|---|---|
| ARM 1 / 2 / 3 | 25 / 26 / 27 | HIGH while that PCB is armed |
| DISARM 1 / 2 / 3 | 18 / 19 / 21 | HIGH while that PCB is disarmed (exactly one of ARM / DISARM is HIGH) |
| ENABLE | 23 | HIGH while enabled; goes LOW only after all PCBs are disarmed |

What each PCB switches:

| PCB | ARM / DISARM pins | Powers | Auto-disarm |
|---|---|---|---|
| **PCB 1** | 25 / 18 | **cameras** (they record as soon as they get power) | after **15 minutes** armed |
| **PCB 2** | 26 / 19 | **CATS telemetry (Vega)**: the Vega starts and calibrates when PCB 2 arms | none |
| **PCB 3** | 27 / 21 | (third arming channel) | none |

**Before every session, check the wiring against this table** with LEDs (330 Ω to GND) on all
seven outputs and nothing live connected: arming PCB *n* must light exactly ARM *n* and turn off
DISARM *n*. A mix-up here (wrong PCB on a pin) looks like a software fault but isn't.

Behaviour:
- **Fresh power-up:** disarmed, not enabled, not quiet.
- **Reset while running** (brownout, crash, watchdog): **comes back in its last state**: armed PCBs armed again, enabled, quiet. A short "disarmed" blip happens while it reboots (about 0.3 s, DISARM pull-ups).
- **Link loss:** if nothing is heard from #1 for 3 s, the rocket only logs `link to #1 lost - everything stays as it is`. **All PCBs and ENABLE stay as they are** (setting `LINK_LOSS_DISARM = false`; `true` brings back the old disarm-on-link-loss).
- **Quiet mode:** sends nothing, keeps its state, **refuses DISARM and ENABLE OFF**. A heartbeat from #1 (i.e. SILENT OFF) ends quiet mode. Only the PCB 1 camera timer still disarms on its own.
- **Cameras:** run on PCB 1's power, so they record while PCB 1 is armed. After **15 minutes** armed, PCB 1 alone is disarmed (also in quiet mode) and the cameras stop. Arming PCB 1 again **after it was disarmed** (DISARM 1, ENABLE OFF, link loss or the timer itself) starts a new 15 minutes; flipping ARM 1 again while PCB 1 is still armed does not reset it. PCB 2 (CATS telemetry) and PCB 3 have no time limit.
- **Anything that disarms PCB 2 switches the Vega off**: ENABLE OFF, DISARM 2, and the short blip while the rocket ESP32 reboots after a reset. Link loss does not.
- Sends its status 20 times a second (only after it has heard #1, and not in quiet mode).

## 4. The ground control page (Pi, port 3000)

Open on the Pi (Firefox starts full screen at boot) or from a laptop on the same network:
`http://<pi-address>:3000` (needs `GROUND_LAN=1`).

- **Rocket tiles:** ENABLE, PCB 1–3 (SAFE / ARMED), cameras (REC while PCB 1 is armed), ESP-NOW (ACTIVE / SILENT / NO LINK).
- **Switch panel:** one light per switch:
  - **green**: the rocket confirmed what the switch asks for
  - **blinking yellow**: switch ON, not confirmed (refused, no link, or on its way)
  - **dark**: switch OFF
- **Graphs** (last 180 s): altitude, velocity, acceleration, ESP-NOW signal.
- **Readouts:** flight state, altitude, max altitude, velocity, max velocity, acceleration, max acceleration, battery, position, CATS link quality, ESP-NOW signal and packets/s, temperatures (#1 / rocket / Pi).
- **Event log** and CSV downloads (`telemetry-log.csv`, `espnow-log.csv`).

Limits of the data:
- **CATS link %** is counted from the packets that arrive. The Ground Station doesn't report RSSI/SNR, pyro continuity or error flags over USB, so those show "–".
- **Acceleration** is estimated from velocity (whole m/s over 0.5 s), so it lags and reads lower than the real peak. Don't use it for go/no-go.

## 5. Launch-day sequence

1. **Pi:** power with the official 27 W supply. #1 and the CATS Ground Station each go into a **blue** USB port. Check on the page: `#1 ONLINE`, `Pi` temperature. CATS Ground Station on its **Live** screen.
2. **Rocket on the rail, upright and still.** Rocket ESP32 power on. Page: ESP-NOW **ACTIVE / rocket link up**, all PCBs SAFE.
3. **All switches OFF** on #1. Then **ENABLE ON**: tile shows ENABLED, ENABLE light green.
4. **ARM 2 (CATS):** the Vega powers up and calibrates. **Don't touch the rocket** until the page shows flight state **READY** and the `CATS` chip shows a link %.
5. **ARM 3.** Wait for its tile to show ARMED and its light to turn green.
6. **ARM 1 (cameras) last,** within 15 minutes of launch: Cameras tile REC. The countdown starts now. If the launch slips past 15 minutes, flip **DISARM 1**, then flip **ARM 1** OFF and ON again to restart it.
7. **SILENT ON** shortly before launch (all 3 PCBs must be armed): ESP-NOW tile SILENT. It stops the ESP-NOW radio traffic so the CATS telemetry has the 2.4 GHz band to itself. (The rocket no longer disarms when it flies out of range, with or without SILENT.)
8. Launch. Watch the telemetry graphs and the CATS link %.

**After recovery / making safe:**
1. **SILENT OFF**, then wait for the link (ESP-NOW ACTIVE).
2. **ENABLE OFF** (disarms all) or the **DISARM** switches. Check that every PCB tile shows SAFE.
3. **Switch the rocket ESP32 off** before handling the rocket.

**Scrub:** ENABLE OFF disarms everything (and switches the Vega off). If quiet mode is on,
**SILENT OFF first**: while SILENT is ON, neither ENABLE OFF nor the DISARM switches do anything.

## 6. Pi commands

| What | Command |
|---|---|
| Deploy from the PC | `cd ~/Desktop/node.js/pi && PI_HOST=<pi-ip> PI_USER=bura2 ./deploy_pi.sh rocket-telemetry` |
| Status | `systemctl status rocket` |
| Restart (after editing `telemetry.env`) | `sudo systemctl restart rocket` |
| Server log | `tail -f ~/rocket-telemetry/logs/ground.log` |
| USB devices | `ls -l /dev/serial/by-id/` |
| USB / power problems | `dmesg -w`, `vcgencmd get_throttled` |

`~/rocket-telemetry/telemetry.env`:
```
TLM_SOURCE=cats-gs
TLM_PORT=/dev/serial/by-id/usb-CATS_CATS_Ground_Station_0-if02
ESPNOW_PORT=/dev/serial/by-id/usb-Silicon_Labs_CP2102_USB_to_UART_Bridge_Controller_0001-if00-port0
GROUND_LAN=1
```
Optional: `PHONE_PAGE=1` (public phone page on port 10000).

## 7. What to watch out for

**Arming and safety**
- **Igniters and charges stay disconnected** during every bench test. Use LEDs on the outputs instead.
- **A reset brings the rocket back armed** (restore after reset). A brownout on the bench can re-arm it. Only a full power-off starts it disarmed.
- **There is no automatic disarm on link loss** (in quiet mode or not). If #1, the Pi or the radio link fails, the rocket **stays armed** until a command reaches it or it is switched off; only PCB 1 (cameras) times out after 15 minutes. Nobody approaches an armed rocket: make it safe from #1 first, and if the link is gone, wait and treat it as live.
- **SILENT is only accepted with all 3 PCBs armed.** If it is refused, the log shows `REFUSED_NOT_READY` and the rocket keeps transmitting.
- **If #1 restarts during quiet mode**, its heartbeats end the rocket's quiet mode.
- **When the link comes back, the rocket follows #1's ENABLE switch.** If ENABLE reads OFF on #1 at that moment (switch off, lost switch ground without SILENT), the rocket disarms all and the Vega goes off.
- **The Vega's power hangs on PCB 2.** Link loss no longer touches it, but a rocket ESP32 reset in flight drops PCB 2 for about 0.3 s, enough to restart the Vega mid-flight. Keep the rocket ESP32's supply clean (see Wiring), and consider giving the Vega its own power switch instead.
- **The camera countdown is 15 minutes.** A long hold after ARM 1 means no footage of the launch.

**Wiring**
- **Rocket-side PCB wiring:** check every ARM / DISARM / ENABLE output against the PCB table in section 3 with LEDs before connecting anything live. Label both ends of every wire.
- **PCB inputs:** a PCB whose ARM input is left unconnected can arm by itself (seen during testing with only ENABLE wired). Always connect ARM and DISARM, and give each ARM input a 10k pull-down on the PCB.
- **Switch ground:** one loose GND wire makes all switches read OFF. Use solid terminals or solder, ideally two GND wires.
- **Lit switches:** use only the two switch contacts (`+` to GND, light-icon terminal to the pin); leave the lamp ground terminal unconnected.
- **Noisy switch wires:** a single spike can count as a flip. Add a 10k pull-up (pin to 3.3 V) and 100 nF (pin to GND) at each switch pin, and keep the wires short or twisted with GND.
- **Rocket ESP32 power:** its own 5 V regulator (≥1 A) and a 470–1000 µF capacitor. Cameras, PCB loads and charges must not pull its supply down, or it resets.
- **Boot pins:** nothing on GPIO 0, 2, 5, 12, 15 or 6–11 of either ESP32. GPIO 12 held HIGH stops the board from booting (`flash read err`, `invalid header`).
- **External antenna:** the ESP32-U needs its antenna plugged in.

**Radio and pairing**
- Each board's `PEER_MAC` must be the **other** board's MAC (printed at boot). After swapping a board, update and reflash the other one.
- `LONG_RANGE`, `WIFI_CHANNEL`, `PMK` and `LMK` must be identical on both boards.
- The keys are in the source code: change them (16 characters, both boards) and keep them out of shared chats.

**Flashing**
- Upload speed **115200**, flash mode **DIO**, **40 MHz**. 921600 fails on these boards.
- A broken upload leaves the board **empty** (`invalid header: 0xffffffff`). Upload again until it ends without an error.
- Close the Serial Monitor before uploading. Disconnect batteries and anything on the RX/TX pins.

**Pi and USB**
- Keep a copy of `telemetry.env` off the Pi. A new SD card loses it, and a line pasted onto another one (seen twice) stops telemetry or the whole service.
- Official 27 W supply. #1 and the Ground Station in the **two blue USB ports** (separate controllers).
- `HC died` in `dmesg` means a USB controller crashed; only a reboot brings it back. Use a powered USB hub for the Ground Station if it happens again.
- `#1 silent for 3 s, reopening` repeating means #1's USB connection drops: check the cable, keep the antenna away from it, keep `TX_POWER` reduced.

**CATS**
- The Vega only runs while **PCB 2 is armed**. No telemetry before ARM 2 is normal.
- The Ground Station must be on the **Live** screen, and its link phrase must match the Vega's.
- Both of the Ground Station's telemetry receivers need firmware 1.2.0 or newer.
- No telemetry: check the Vega's power, its antenna and the link phrase first. The raw check is
  `stty -F /dev/ttyACM0 115200 raw -echo && timeout 15 cat /dev/ttyACM0` (stop the service first): it should show `Link 1: …` lines.
