// =============== NODE #2 – ROCKET (ARMING) ===============
// Sits in the rocket and drives the 3 arming PCBs, each with an ARM and a DISARM output, plus one
// ENABLE output. Talks only to #1 over ESP-NOW.
//
//   #1 (ground station) --ESP-NOW--> this board --> arming PCB 1, 2, 3
//
//   - a fresh power-up starts DISARMED and not enabled. After a reset while running (brownout,
//     crash, watchdog - e.g. mid flight) it comes back in its last state: armed PCBs stay armed,
//     ENABLE and quiet mode as before (saved in flash on every change, see RESTORE_*)
//   - ENABLE (from #1's ENABLE switch, also synced in every heartbeat) allows arming;
//     disabling disarms all PCBs
//   - ARM / DISARM work per PCB (bit mask); ARM is refused while not enabled
//   - QUIET mode (#1's SILENT switch, only once enabled and all PCBs are armed):
//     this board stops sending status packets so the CATS telemetry radio has the band
//     to itself, keeps its state and does NOT disarm on silence. It keeps listening:
//     commands still work, and a heartbeat from #1 ends quiet mode.
//   - nothing from #1 for LINK_LOSS_DISARM_MS (not quiet): with LINK_LOSS_DISARM = false (now)
//     only logged, everything stays armed / enabled; with true -> disarm all and disable.
//     Making the rocket safe therefore needs a command from #1 (or switching it off).
//   - PCB 1 (the cameras' power) armed for CAMERA_TIMEOUT_MS (15 minutes, counted across resets)
//     -> PCB 1 alone is disarmed, also in quiet mode. PCB 2 (CATS telemetry) and PCB 3 have no
//     time limit.
//   - cameras: no control here. They record as soon as they get power, and they are powered
//     through PCB 1, so they start with ARM 1. #1 is told "cameras on" while PCB 1 is armed.
//   - no LEDs on this board: #1 and the ground control page show what this board confirmed
//
// USB serial (115200) is only a debug log.

#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_system.h>
#include <Preferences.h>

// ---------- settings ----------
uint8_t PEER_MAC[6] = {0x1C,0xC3,0xAB,0xB8,0x0D,0x28};  // MAC of #1 (#1 prints it at boot)
const uint8_t WIFI_CHANNEL = 1;          // same on both boards
// ESP-NOW Long Range (Espressif LR mode, 250-500 kbit/s): much more range, up to about 1 km with
// line of sight. MUST be the same on both boards: an LR board does not hear a normal one.
const bool LONG_RANGE = true;
const char PMK[] = "zdenko-in-bin-69";   // exactly 16 characters, same on both boards
const char LMK[] = "zdenko-in-bin-69";   // exactly 16 characters, same on both boards

const int NUM_PCBS = 3;
// classic ESP32 (ESP32-WROOM-32 / 32U, "ESP32 Dev Module" / "FM DevKit"):
// never 6-11 (flash), 34-39 are inputs only, keep the strapping pins 0/2/5/12/15 off the PCBs.
// Each arming PCB has two inputs, both held (not pulsed):
//   ARM_PINS[n]     HIGH while PCB n is armed           (10k pull-down on each)
//   DISARM_PINS[n]  HIGH while PCB n is disarmed        (10k pull-up on each: disarmed while
//                                                        the ESP boots, its pins float then)
// Exactly one of the two is HIGH. On a change the old one goes LOW first, so they are never
// HIGH together.
const int ARM_PINS[NUM_PCBS] = {25, 26, 27};
const int DISARM_PINS[NUM_PCBS] = {18, 19, 21};
// one output to all PCBs, HIGH while enabled (#1's ENABLE switch); goes LOW only after all PCBs
// are disarmed. 10k pull-down. -1 = not used
const int ENABLE_PIN = 23;
const bool ARM_ACTIVE_HIGH = true;       // for ARM, DISARM and ENABLE: true = HIGH means "on"
// optional "armed" signal back from each PCB, -1 = not wired
const int FEEDBACK_PINS[NUM_PCBS] = {-1, -1, -1};
const bool FEEDBACK_ACTIVE_HIGH = true;
const int CAMERA_PCB = 0;                // PCB 1 (0-based) powers the cameras; PCB 2 = CATS telemetry

const uint32_t LINK_LOSS_DISARM_MS = 3000;
// false: losing the link to #1 changes nothing, all PCBs and ENABLE stay as they are (the Vega
// on PCB 2 keeps its power). true: disarm all and disable after LINK_LOSS_DISARM_MS of silence.
const bool LINK_LOSS_DISARM = false;
const uint32_t CAMERA_TIMEOUT_MS = 15UL * 60 * 1000;   // PCB 1 (cameras) disarmed after 15 minutes armed
const uint32_t STATUS_MS = 50;           // 20 per second: #1 measures the signal strength on these
const uint32_t TEMP_READ_MS = 1000;

// Restoring the last state after a reset. A reset while running (brownout when a charge fires,
// crash, watchdog) restores it, so a reset mid flight doesn't disarm. A fresh power-up (battery
// connected, power switch, USB upload) does NOT by default: otherwise a rocket switched off
// while armed, e.g. after recovery, would come back armed on the bench. true = restore on
// power-up too (only if you accept that).
const bool RESTORE_AFTER_POWER_ON = false;
const uint32_t SAVE_CAMERA_TIME_MS = 60000;            // how often PCB 1's armed time is saved

// ---------- packet shared with #1 (keep identical in both sketches) ----------
enum : uint8_t { P_HB = 1, P_CMD = 2, P_ACK = 3, P_ST = 4 };
enum : uint8_t { C_ARM = 1, C_DISARM = 2, C_ENABLE = 3, C_QUIET = 4, C_CAMERA = 5 };
enum : uint8_t { F_ENABLED = 1, F_QUIET = 2, F_CAMERAS = 4 };   // rocket state / in HB: ENABLE switch
enum : uint8_t { RES_OK = 0, RES_REFUSED = 1 };
const uint8_t MAGIC = 0xA9;
const int16_t TEMP_NONE = -32768;
const uint8_t ALL_PCBS = (1 << NUM_PCBS) - 1;

struct __attribute__((packed)) Packet {
  uint8_t magic, type;
  uint32_t id;
  uint8_t cmd, arg;   // ARM / DISARM: PCB mask (bit 0 = PCB 1); ENABLE / QUIET / CAMERA: 0 or 1
  uint8_t armed;      // rocket: armed PCB mask
  int8_t feedback;    // rocket: PCB feedback mask, -1 = no feedback wires
  uint8_t flags;      // F_ENABLED / F_QUIET / F_CAMERAS
  uint8_t result;     // ACK: RES_OK / RES_REFUSED
  int16_t temp10;     // rocket chip temperature in 0.1 °C, TEMP_NONE = not known
};

// ---------- ESP-NOW ----------
QueueHandle_t rxQueue;

static void queuePacket(const uint8_t *src, const uint8_t *data, int len) {
  if (memcmp(src, PEER_MAC, 6) != 0 || len != sizeof(Packet)) return;
  Packet p;
  memcpy(&p, data, sizeof p);
  if (p.magic == MAGIC) xQueueSend(rxQueue, &p, 0);
}

#if ESP_ARDUINO_VERSION_MAJOR >= 3
void onRecv(const esp_now_recv_info_t *info, const uint8_t *data, int len) { queuePacket(info->src_addr, data, len); }
#else
void onRecv(const uint8_t *mac, const uint8_t *data, int len) { queuePacket(mac, data, len); }
#endif

void setupEspNow() {
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  WiFi.setSleep(false);   // no modem sleep: fewer lost packets
  // Long Range only: both boards talk LR, nothing else (set before ESP-NOW starts)
  if (LONG_RANGE && esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_LR) != ESP_OK)
    Serial.println("[#2] could not switch on ESP-NOW Long Range");
  esp_wifi_set_channel(WIFI_CHANNEL, WIFI_SECOND_CHAN_NONE);
  if (esp_now_init() != ESP_OK) {
    Serial.println("[#2] ESP-NOW init failed, restarting");
    delay(1000);
    ESP.restart();       // a software reset: the state is restored after it
  }
  esp_now_set_pmk((const uint8_t *)PMK);
  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, PEER_MAC, 6);
  peer.channel = WIFI_CHANNEL;
  peer.ifidx = WIFI_IF_STA;
  peer.encrypt = true;
  memcpy(peer.lmk, LMK, 16);
  if (esp_now_add_peer(&peer) != ESP_OK) Serial.println("[#2] could not add #1 as peer - check PEER_MAC");
  esp_now_register_recv_cb(onRecv);
}

// ---------- state ----------
uint8_t armed = 0;       // armed PCB mask
bool enabled = false;
bool quiet = false;
bool seen1 = false;
bool linkLostLogged = false;
uint32_t lastRx = 0, lastStatus = 0, lastCmdId = 0, lastTempRead = 0;
uint32_t cameraMs = 0;   // time PCB 1 (cameras) has been armed, counted across resets
uint32_t lastTick = 0, lastSave = 0;
int16_t temp10 = TEMP_NONE;
Packet lastAck = {};     // re-sent when #1 repeats a command

// ---------- saved state (flash, survives resets) ----------
Preferences prefs;
struct __attribute__((packed)) Saved {
  uint8_t armed;
  uint8_t enabled;
  uint8_t quiet;
  uint32_t cameraMs;
};
bool restoring = true;   // no saving while the saved state is being put back

void saveState() {
  if (restoring) return;
  Saved s = {armed, enabled, quiet, cameraMs};
  prefs.putBytes("state", &s, sizeof s);
  lastSave = millis();
}

// ---------- arming ----------
// drive one PCB input: on = that input active
void pcbInput(int pin, bool on) {
  if (pin >= 0) digitalWrite(pin, on == ARM_ACTIVE_HIGH ? HIGH : LOW);
}

void setArmed(uint8_t mask, const char *why) {
  mask &= ALL_PCBS;
  for (int i = 0; i < NUM_PCBS; i++) {
    bool on = mask & (1 << i);
    // the input being switched off goes first, so ARM and DISARM are never on together
    if (on) {
      pcbInput(DISARM_PINS[i], false);
      pcbInput(ARM_PINS[i], true);
    } else {
      pcbInput(ARM_PINS[i], false);
      pcbInput(DISARM_PINS[i], true);
    }
    if (on != (bool)(armed & (1 << i))) Serial.printf("[#2] PCB %d %s (%s)\n", i + 1, on ? "ARMED" : "DISARMED", why);
  }
  bool changed = mask != armed;
  armed = mask;
  if (!(armed & (1 << CAMERA_PCB))) cameraMs = 0;   // the countdown starts again when PCB 1 is armed again
  if (changed) saveState();
}

void setEnabled(bool on, const char *why) {
  bool changed = on != enabled;
  if (changed) Serial.printf("[#2] %s (%s)\n", on ? "ENABLED" : "DISABLED", why);
  enabled = on;
  if (!on) setArmed(0, why);   // disarm first, then take ENABLE away
  pcbInput(ENABLE_PIN, on);
  if (changed) saveState();
}

void setQuiet(bool on, const char *why) {
  bool changed = on != quiet;
  if (changed) Serial.printf("[#2] quiet mode %s (%s)\n", on ? "ON" : "OFF", why);
  quiet = on;
  if (changed) saveState();
}

// PCB feedback mask, -1 when no feedback wires; PCBs without a wire count as commanded
int8_t feedback() {
  bool any = false;
  uint8_t mask = 0;
  for (int i = 0; i < NUM_PCBS; i++) {
    if (FEEDBACK_PINS[i] < 0) {
      mask |= armed & (1 << i);
      continue;
    }
    any = true;
    if ((digitalRead(FEEDBACK_PINS[i]) == HIGH) == FEEDBACK_ACTIVE_HIGH) mask |= 1 << i;
  }
  return any ? (int8_t)mask : -1;
}

Packet makePacket(uint8_t type, uint32_t id = 0, uint8_t cmd = 0, uint8_t arg = 0, uint8_t result = RES_OK) {
  Packet p = {};
  p.magic = MAGIC;
  p.type = type;
  p.id = id;
  p.cmd = cmd;
  p.arg = arg;
  p.armed = armed;
  p.feedback = feedback();
  // the cameras run on PCB 1's power: "recording" while PCB 1 is armed
  bool cameras = armed & (1 << CAMERA_PCB);
  p.flags = (enabled ? F_ENABLED : 0) | (quiet ? F_QUIET : 0) | (cameras ? F_CAMERAS : 0);
  p.result = result;
  p.temp10 = temp10;
  return p;
}

void send(const Packet &p) { esp_now_send(PEER_MAC, (const uint8_t *)&p, sizeof p); }

void handleCommand(const Packet &p) {
  if (p.id == lastCmdId) return send(lastAck);   // our ACK got lost, #1 repeated the command

  uint8_t result = RES_OK;
  switch (p.cmd) {
    case C_ARM:
      if (!enabled) result = RES_REFUSED;
      else setArmed(armed | p.arg, "command");
      break;
    case C_DISARM:   // no disarming in quiet mode: SILENT OFF on #1 first
      if (quiet) result = RES_REFUSED;
      else setArmed(armed & ~p.arg, "command");
      break;
    case C_ENABLE:   // ENABLE OFF disarms all: not in quiet mode either
      if (quiet && !p.arg) result = RES_REFUSED;
      else setEnabled(p.arg, "command");
      break;
    case C_QUIET:
      if (p.arg && !(enabled && (armed & ALL_PCBS) == ALL_PCBS)) result = RES_REFUSED;
      else setQuiet(p.arg, "command");
      break;
    case C_CAMERA:   // cameras follow PCB 1's power, there is nothing to switch here
    default:
      result = RES_REFUSED;
  }
  Serial.printf("[#2] CMD id=%lu %u arg=%u -> %s\n", (unsigned long)p.id, p.cmd, p.arg, result == RES_OK ? "OK" : "REFUSED");
  lastCmdId = p.id;
  lastAck = makePacket(P_ACK, p.id, p.cmd, p.arg, result);
  send(lastAck);   // answered even in quiet mode: one short packet per command
}

const char *resetName(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON: return "power-up";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_PANIC: return "crash";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT: return "watchdog";
    case ESP_RST_SW: return "software restart";
    case ESP_RST_DEEPSLEEP: return "deep sleep";
    default: return "other reset";
  }
}

void setup() {
  // safe outputs before anything else: DISARM first, so the PCBs see "disarmed" before the ARM
  // outputs exist (each level is written before and again after pinMode, which may reset it)
  for (int i = 0; i < NUM_PCBS; i++) {
    pcbInput(DISARM_PINS[i], true);
    if (DISARM_PINS[i] >= 0) pinMode(DISARM_PINS[i], OUTPUT);
    pcbInput(DISARM_PINS[i], true);
    pcbInput(ARM_PINS[i], false);
    pinMode(ARM_PINS[i], OUTPUT);
    pcbInput(ARM_PINS[i], false);
  }
  pcbInput(ENABLE_PIN, false);
  if (ENABLE_PIN >= 0) pinMode(ENABLE_PIN, OUTPUT);
  pcbInput(ENABLE_PIN, false);
  for (int i = 0; i < NUM_PCBS; i++)
    if (FEEDBACK_PINS[i] >= 0) pinMode(FEEDBACK_PINS[i], INPUT);

  Serial.begin(115200);

  // put back the state from before the reset (see RESTORE_AFTER_POWER_ON)
  prefs.begin("rocket", false);
  esp_reset_reason_t why = esp_reset_reason();
  Saved s = {};
  bool have = prefs.getBytes("state", &s, sizeof s) == sizeof s;
  bool restore = have && (why != ESP_RST_POWERON || RESTORE_AFTER_POWER_ON);
  if (restore) {
    uint8_t mask = s.armed;
    if (s.cameraMs >= CAMERA_TIMEOUT_MS) mask &= ~(1 << CAMERA_PCB);   // its 15 minutes were already up
    cameraMs = s.cameraMs;
    setEnabled(s.enabled, "restored after reset");
    if (s.enabled) setArmed(mask, "restored after reset");
    setQuiet(s.quiet, "restored after reset");
  } else {
    setEnabled(false, "boot");
    setArmed(0, "boot");
  }
  restoring = false;
  saveState();
  Serial.printf("[#2] started after %s: %s, armed mask %u, %s%s\n", resetName(why),
                restore ? "last state RESTORED" : "fresh start", armed, enabled ? "enabled" : "not enabled",
                quiet ? ", quiet" : "");

  rxQueue = xQueueCreate(16, sizeof(Packet));
  setupEspNow();
  lastRx = lastTick = lastSave = millis();   // #1 gets LINK_LOSS_DISARM_MS to be heard after a reset
  Serial.printf("[#2] ready, MAC %s\n", WiFi.macAddress().c_str());
}

void loop() {
  Packet p;
  while (xQueueReceive(rxQueue, &p, 0) == pdTRUE) {
    if (!seen1 || millis() - lastRx > LINK_LOSS_DISARM_MS) Serial.println("[#2] link to #1 up");
    seen1 = true;
    lastRx = millis();
    if (p.type == P_HB) {
      if (quiet) setQuiet(false, "heartbeat from #1");   // #1 only heart-beats when not quiet
      setEnabled(p.flags & F_ENABLED, "ENABLE switch");
    } else if (p.type == P_CMD) {
      handleCommand(p);
    }
  }

  uint32_t now = millis();

  // no word from #1 for LINK_LOSS_DISARM_MS (not in quiet mode): only logged, the PCBs and ENABLE
  // stay as they are. With LINK_LOSS_DISARM = true it disarms all and disables instead.
  bool linkLost = !quiet && (armed || enabled) && now - lastRx > LINK_LOSS_DISARM_MS;
  if (linkLost && !linkLostLogged) {
    Serial.println(LINK_LOSS_DISARM ? "[#2] link to #1 lost" : "[#2] link to #1 lost - everything stays as it is");
    linkLostLogged = true;
  }
  if (!linkLost) linkLostLogged = false;
  if (linkLost && LINK_LOSS_DISARM) {
    setEnabled(false, "link lost");
    linkLostLogged = false;
  }

  // camera timer: PCB 1 alone is disarmed after CAMERA_TIMEOUT_MS armed, also in quiet mode;
  // the time is saved now and then so it keeps counting across a reset
  bool cameraArmed = armed & (1 << CAMERA_PCB);
  if (cameraArmed) cameraMs += now - lastTick;
  lastTick = now;
  if (cameraArmed && cameraMs >= CAMERA_TIMEOUT_MS) {
    Serial.printf("[#2] PCB 1 (cameras) armed for %lu minutes\n", (unsigned long)(CAMERA_TIMEOUT_MS / 60000));
    setArmed(armed & ~(1 << CAMERA_PCB), "camera timeout");
  } else if (cameraArmed && now - lastSave >= SAVE_CAMERA_TIME_MS) {
    saveState();
  }

  if (seen1 && !quiet && now - lastStatus >= STATUS_MS) {
    lastStatus = now;
    send(makePacket(P_ST));
  }

  if (temp10 == TEMP_NONE || now - lastTempRead >= TEMP_READ_MS) {
    lastTempRead = now;
    temp10 = (int16_t)lroundf(temperatureRead() * 10);
  }
}
