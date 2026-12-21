# Risk assessment: Bura II arming, telemetry and ground station

Version: 23 October 2026. Describes the system as flashed now (see `OPERATIONS.md`):

- **#1** (`gs_node1_station`): ENABLE, SILENT, ARM 1–3 and DISARM 1–3 switches, buzzer, heartbeat
  every 250 ms, ENABLE locked while SILENT is ON, lost-switch-ground check on SILENT OFF,
  ESP-NOW Long Range at 13 dBm.
- **Rocket ESP32** (`gs_node2_rocket`): ARM / DISARM per PCB plus one ENABLE output, **no disarm on
  link loss** (`LINK_LOSS_DISARM = false`: only logged), quiet mode, **restore of the last state after a reset**, PCB 1 =
  cameras with a 15-minute auto-disarm, PCB 2 = CATS Vega power, PCB 3 = third channel.
- **Raspberry Pi 5** (32-bit Raspberry Pi OS): display-only ground control page, CSV logs, CATS
  Ground Station 1.3.3 on USB.

This covers the electronics and software. It does not replace the range safety officer, the site
rules, or a review of the energetics (igniters, charges, motor) by someone qualified for them.

## How to read the tables

- **Severity (S):** 1 nuisance · 3 mission lost / hardware damaged · 5 injury possible
- **Likelihood (L):** 1 very unlikely · 3 plausible over a season · 5 expected
- **Risk = S × L:** **15+ high** (act before flight) · **8–14 medium** (fix or cover by procedure) · **below 8 low**
- **Seen** = has already happened during development

## 1. Arming

| ID | Hazard | Cause | S | L | Risk | In place now | Recommendation |
|---|---|---|---|---|---|---|---|
| A1 | A PCB arms with nobody commanding it | PCB ARM input floating (**seen**: armed with only ENABLE wired), glitch at power-up, firmware fault | 5 | 3 | **15** | Rocket boots disarmed; DISARM driven first; ARM/DISARM never both HIGH | **Physical arming key or shunt** in each PCB's output, removed only at the pad. 10k pull-down on every PCB ARM input. Always wire ARM and DISARM together. |
| A2 | Rocket comes back **armed** after a reset | Restore after reset: brownout, crash or watchdog restores armed / enabled / quiet | 5 | 2 | 10 | Fresh power-up starts disarmed; reason printed in the log | Treat a powered rocket as live at all times. Igniters disconnected on the bench. Fix supply dips (A6). |
| A3 | Wrong PCB armed or wrong output used | Rocket-side wiring mixed up (**seen**) | 4 | 3 | 12 | PCB map in `OPERATIONS.md` | LED check of all 7 outputs before every session; label both ends of every wire; keyed connectors. |
| A4 | Rocket stays armed and unreachable | **No automatic disarm on link loss** (by choice, so the Vega keeps power), and **no disarm at all while SILENT is ON** (by choice, so nothing is disarmed by mistake in flight); only PCB 1 has a timer (15 min). Ground station, Pi or radio failure leaves the rocket armed | 5 | 3 | **15** | SILENT OFF, then DISARM / ENABLE OFF from #1 when the link is back; link loss is logged | Rule: an armed rocket without link is live; nobody approaches it until it is made safe from #1 or its power is switched off by a **physical key reachable without touching the pyro side**. Consider a long timer for PCB 3 (e.g. 2 h). |
| A5 | Switch flip counted that nobody made | Noise spike on a switch wire counts as a flip (50 ms debounce accepts single spikes; **seen**: ENABLE/ARM 1 flicker) | 4 | 3 | 12 | ARM refused while ENABLE is OFF; buzzer beeps on every change | 10k pull-up + 100 nF at every switch pin; short or twisted wires; the switch-light panel and buzzer are the check. |
| A6 | Rocket ESP32 resets when a load switches on | Cameras' start-up current (PCB 1), relays without flyback diodes, shared supply (**seen**: link lost on arming, `invalid header` on battery) | 4 | 3 | 12 | Restore after reset keeps the state | Own 5 V regulator ≥1 A for the ESP32, 470–1000 µF at its pins, flyback diodes, cameras on their own supply. |
| A7 | **Vega switched off in flight** | PCB 2 powers the Vega; a rocket ESP32 reset drops PCB 2 for ~0.3 s | 5 | 2 | 10 | Restore re-arms PCB 2 after a reset; link loss no longer disarms | Power the Vega independently (own switch / battery), or a latching arming circuit. A6 must be fixed. |
| A8 | Switch knocked or flipped by mistake | Exposed toggle switches | 4 | 3 | 12 | ENABLE interlock; while SILENT is ON no disarm is possible (ENABLE and DISARM locked on #1, refused by the rocket); one beep per change | Guarded switches for ENABLE, ARM 1–3 and SILENT; keyed ENABLE; checklist read out loud. |
| A9 | Lost switch ground | One GND wire for all switches (**seen**: faulty ground pin) | 3 | 3 | 9 | With SILENT ON: ignored, rocket stays quiet and armed. Without SILENT: all OFF → ENABLE OFF via command and heartbeat → disarm all, Vega off | Screw terminals or solder, two GND wires to the panel. |
| A10 | Board doesn't start, or starts wrong | Something on a boot pin (GPIO 12 → `flash read err`), empty flash after a broken upload (`invalid header`) (**both seen**) | 3 | 3 | 9 | Pins chosen off 0/2/5/12/15/6–11 | Nothing on boot pins on either board; upload at 115200 / DIO / 40 MHz; check the boot log after every flash. |
| A11 | Operator trusts a wrong display | Stale data, command lost (`NO_REPLY`), page shows switch position not PCB state | 5 | 2 | 10 | Lights green only on rocket confirmation; data greys out after 3 s | Go/no-go only on the tiles and green lights. Add PCB feedback wires (`FEEDBACK_PINS`) so SAFE comes from the PCBs. |

## 2. Radio link (ESP-NOW)

| ID | Hazard | Cause | S | L | Risk | In place now | Recommendation |
|---|---|---|---|---|---|---|---|
| E1 | Commands from someone else's radio | Encryption keys are in the source and have been shared in chats | 5 | 1 | 5 | Encrypted ESP-NOW, MAC filtering, ENABLE interlock | **New 16-character PMK and LMK** on both boards, kept out of git and chats. |
| E2 | No link after a board change | `PEER_MAC`, `LONG_RANGE`, channel or keys differ between the boards (**seen**) | 2 | 3 | 6 | Each board prints its MAC at boot | Pairing check on the checklist; both boards always flashed together. |
| E3 | Link lost on the pad or in flight | 2.4 GHz interference, range, rocket body | 2 | 3 | 6 | Rocket keeps its state (no disarm); logged | Long Range mode; range test with the rocket assembled; see A4 for the safety side. |
| E4 | #1 drops off the Pi | #1's own radio disturbs its USB chip (**seen**: `cp210x -110`) | 2 | 3 | 6 | #1 at 13 dBm | Short shielded cable, antenna away from it, capacitor on #1. |

## 3. Telemetry (CATS)

| ID | Hazard | Cause | S | L | Risk | In place now | Recommendation |
|---|---|---|---|---|---|---|---|
| T1 | Telemetry disturbed by our own radios | ESP-NOW (Long Range: longer packets), Pi Wi-Fi and CATS share 2.4 GHz | 3 | 3 | 9 | SILENT stops ESP-NOW | Pi on Ethernet or 5 GHz; antennas ≥30 cm apart; compare CATS link % with ESP-NOW on and off. |
| T2 | No telemetry at the pad | Vega off (PCB 2 not armed), link phrase, Ground Station not on Live, receivers <1.2.0 (**seen**) | 3 | 3 | 9 | Link % and data age on the page | Checklist: ARM 2 → READY on the page before continuing. |
| T3 | Wrong flight data used | No RSSI / pyro continuity / errors over USB; acceleration estimated | 2 | 3 | 6 | Shown as "–" and "est." | No go/no-go on estimated values; check continuity on the Vega before closing the rocket. |
| T4 | Bad calibration | Vega powers up (ARM 2) while the rocket is moving or not upright | 4 | 2 | 8 | — | ARM 2 only with the rocket upright and still on the rail; wait for READY. |

## 4. Ground station (Pi)

| ID | Hazard | Cause | S | L | Risk | In place now | Recommendation |
|---|---|---|---|---|---|---|---|
| G1 | Commands from a web page | Pages exposed on the network | 5 | 1 | 5 | **Display only**: the server ignores browser input; #1 ignores host commands | Keep it that way. `GROUND_LAN=1` only on a trusted network. |
| G2 | USB controller crash | Ground Station and #1 on one controller, charging current (**seen**: `HC died`) | 3 | 3 | 9 | Devices in the two blue ports | Official 27 W supply; powered hub for the Ground Station; reboot clears it. |
| G3 | Ground station not running | Broken `telemetry.env` (**seen** twice), new SD card, 32-bit OS quirks | 3 | 3 | 9 | Start script stops with a clear message | Keep a copy of `telemetry.env`; move to 64-bit Raspberry Pi OS; full test after every change. |
| G4 | Pi crash or power loss | Battery, overheating, SD corruption | 3 | 2 | 6 | Service restarts the servers; #1 and switches work without the Pi; Pi temperature shown | UPS or power bank with pass-through; shade the Pi. |
| G5 | Logs lost or wrong times | No RTC, SD card | 2 | 3 | 6 | CSV logs with Pi time and Vega time | Copy logs after every flight day; add an RTC. |

## 5. Cameras

| ID | Hazard | Cause | S | L | Risk | In place now | Recommendation |
|---|---|---|---|---|---|---|---|
| C1 | No launch footage | 15-minute auto-disarm of PCB 1 runs out during a hold | 2 | 3 | 6 | Countdown restarts on every ARM 1 | ARM 1 last; re-arm PCB 1 if the hold passes 15 minutes. |
| C2 | Corrupt last file | Power cut stops the recording | 1 | 3 | 3 | — | Bench test that cut-off files play. |
| C3 | Camera start-up resets the rocket ESP32 | Inrush on the shared supply | 3 | 3 | 9 | — | See A6: cameras on their own regulator. |

## 6. Top 10 before the next flight

1. **Physical arming key or shunt** in every PCB output, and **10k pull-downs on the PCB ARM inputs** (A1).
2. **Independent power for the Vega**, or at least a clean, separate supply for the rocket ESP32 (A6, A7).
3. **LED wiring check** of all rocket outputs against the PCB map before every session; labelled wires (A3).
4. **New ESP-NOW keys**, out of the source code and chats (E1).
5. **10k pull-up + 100 nF on every switch pin**; solid switch ground (A5, A9).
6. **Guarded switches** and a keyed ENABLE (A8).
7. **Written checklist**: arming order (ARM 2 → READY → ARM 3 → ARM 1 → SILENT), making safe, what to do when the link is lost while armed, pairing and firmware checks (A4, T2, T4, E2).
8. **Pi:** official 27 W supply, devices in separate blue ports, powered hub on hand, `telemetry.env` backup, 64-bit OS (G2, G3).
9. **PCB feedback wires**, so SAFE comes from the PCBs (A11).
10. **RF test** with all radios on: CATS link % with ESP-NOW on/off, Pi on Ethernet (T1, E3).
