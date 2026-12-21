// =============== NODE #1 – GROUND STATION LINK ===============
// Plugged into the Raspberry Pi / PC by USB. Turns the switches on the ground station into
// ESP-NOW commands for the rocket node and reports switches and rocket state to the Pi.
// The Pi and its web pages only DISPLAY: commands come from these switches only.
//
//   Pi <--USB-- #1 --ESP-NOW--> rocket ESP32 (gs_node2_rocket) --> 3 arming PCBs
//   (the cameras run on PCB 1's power: they record while PCB 1 is armed, no switch of their own;
//    PCB 2 powers the CATS telemetry)
//
// Switches (toggle switches, ON = pin pulled to GND):
//   ENABLE      interlock. Arming only works while it is ON; turning it OFF disarms all PCBs.
//   ARM 1..3    flipped ON  -> arm PCB n      (flipping back OFF does nothing)
//   DISARM 1..3 flipped ON  -> disarm PCB n   (flipping back OFF does nothing)
//   SILENT      flipped ON  -> ESP-NOW quiet mode, so it doesn't disturb the CATS telemetry radio
//               in the same enclosure. Only accepted while ENABLE is ON and all 3 PCBs are armed.
//               Quiet: no heartbeats, no status packets; the rocket keeps its state and does NOT
//               disarm on silence. A flipped switch still sends that one command.
//               Flipped OFF -> normal traffic again.
// Starting positions never send commands (ENABLE's position is synced in the heartbeat).
// While SILENT is ON, ENABLE is locked: flipping it is ignored until SILENT is OFF again.
// SILENT OFF together with other switches going OFF (switch ground lost) is ignored: see checkSilentOff().
//
// No LEDs on this board: the ground control page shows one light per switch (the led mask in
// the ST line), ON once the rocket CONFIRMS the state that switch asks for
//   ENABLE  rocket enabled         ARM n     PCB n armed       DISARM n  PCB n safe
//   SILENT  quiet mode confirmed
// (switch ON but light off = not confirmed: refused, no link, or still on its way)
// Buzzer: one beep each time a switch changes position, nothing else.
//
// From the host (115200 baud, one line each):
//   HB                          heartbeat, every 250 ms
//   STREAM,1 | STREAM,0         RSSI / TEMP lines on or off
// To the host:
//   READY,<mac>
//   ST,<link>,<armed mask>,<feedback mask>,<rocket enabled>,<quiet>,<cameras>,
//      <enable sw>,<silent sw>,<camera sw>,<arm sw mask>,<disarm sw mask>,<led mask>
//        <cameras> = PCB 1 armed (it powers them); <camera sw> is always -1 (no camera switch)
//        every 250 ms; -1 = unknown. While quiet the rocket values are the last known ones.
//        led mask: bit 0 ENABLE, 1 SILENT, 2 unused (was CAMERA), 3..5 ARM 1..3, 6..8 DISARM 1..3
//   LOCAL,<id>,<cmd>,<arg>,<reason>                     command started by a switch
//   ACK,<id>,<cmd>,<arg>,<result>,<tries>,<ms>,<armed mask>
//        result: OK | NO_REPLY | REFUSED_ENABLE | REFUSED_NOT_READY | REFUSED_LINK | REFUSED_ROCKET | QUEUE_FULL
//   LOG,<text>
//   RSSI,<avg dBm>,<weakest>,<strongest>,<packets>  every 100 ms  \  only after STREAM,1
//   TEMP,<#1 °C>,<rocket °C>                         every second   /

#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>

// ---------- settings ----------
uint8_t PEER_MAC[6] = {0x88,0x13,0xBF,0x01,0x55,0x10};  // MAC of the rocket node (it prints it at boot)
const uint8_t WIFI_CHANNEL = 1;          // same on both boards
// ESP-NOW Long Range (Espressif LR mode, 250-500 kbit/s): much more range, up to about 1 km with
// line of sight. MUST be the same on both boards: an LR board does not hear a normal one.
const bool LONG_RANGE = true;
// transmit power in 0.25 dBm steps (8..84; 84 = 21 dBm = maximum). Full power right next to the
// board's own USB chip and cable can make the USB connection to the Pi hang (cp210x -110 errors).
// 52 = 13 dBm: still plenty of range in Long Range mode, far less disturbance and current.
const int8_t TX_POWER = 52;
const char PMK[] = "zdenko-in-bin-69";   // exactly 16 characters, same on both boards
const char LMK[] = "zdenko-in-bin-69";   // exactly 16 characters, same on both boards

const uint32_t HOST_TIMEOUT_MS = 2000;   // no line from the host -> host counts as gone
const uint32_t HB_MS = 250;
const uint32_t STATUS_MS = 250;
const uint32_t LINK_TIMEOUT_MS = 1500;   // no packet from the rocket -> link down
const uint32_t RETRY_MS = 200;           // the rocket answers right away
const uint8_t MAX_TRIES = 5;

// ---------- switches, buzzer ----------
// The pin set is picked by the board selected in the Arduino IDE.
const int NUM_PCBS = 3;

// classic ESP32 DevKit (WROOM). Switches never on GPIO 6-11 (flash), 12 (boot voltage),
// 0 (boot button) or 34-39 (no pull-ups). The buzzer is not on 12: a module with a pull-up
// there stops the board from booting.
const int ENABLE_PIN = 32, SILENT_PIN = 33;
const int ARM_PINS[NUM_PCBS] = {25, 26, 27};      // ARM 1, 2, 3
const int DISARM_PINS[NUM_PCBS] = {18, 19, 21};   // DISARM 1, 2, 3
const int buzzerPin = 23;

const uint32_t DEBOUNCE_MS = 50;

const unsigned long buzzMs = 100;       // length of the beep
const bool passiveBuzzer = false;       // true for a passive buzzer
const bool buzzerActiveLow = true;      // true = module beeps on LOW
const int toneHz = 200;

// ---------- packet shared with the rocket node (keep identical in both sketches) ----------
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

// a command waiting to be sent to the rocket
struct Cmd {
  uint32_t id;
  uint8_t cmd, arg;
};

// ---------- ESP-NOW ----------
const int8_t RSSI_NONE = -128;   // signal strength not known (ESP32 Arduino core 2.x)

struct RxItem {
  Packet p;
  int8_t rssi;   // signal strength of this packet in dBm
};
QueueHandle_t rxQueue;

static void queuePacket(const uint8_t *src, const uint8_t *data, int len, int8_t rssi) {
  if (memcmp(src, PEER_MAC, 6) != 0 || len != sizeof(Packet)) return;
  RxItem item;
  memcpy(&item.p, data, sizeof item.p);
  item.rssi = rssi;
  if (item.p.magic == MAGIC) xQueueSend(rxQueue, &item, 0);
}

#if ESP_ARDUINO_VERSION_MAJOR >= 3
void onRecv(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
  queuePacket(info->src_addr, data, len, info->rx_ctrl ? info->rx_ctrl->rssi : RSSI_NONE);
}
#else
void onRecv(const uint8_t *mac, const uint8_t *data, int len) { queuePacket(mac, data, len, RSSI_NONE); }
#endif

void setupEspNow() {
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  WiFi.setSleep(false);   // no modem sleep: fewer lost packets
  // Long Range only: both boards talk LR, nothing else (set before ESP-NOW starts)
  if (LONG_RANGE && esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_LR) != ESP_OK)
    Serial.println("LOG,could not switch on ESP-NOW Long Range");
  esp_wifi_set_channel(WIFI_CHANNEL, WIFI_SECOND_CHAN_NONE);
  if (esp_wifi_set_max_tx_power(TX_POWER) != ESP_OK) Serial.println("LOG,could not set the transmit power");
  if (esp_now_init() != ESP_OK) {
    Serial.println("LOG,ESP-NOW init failed, restarting");
    delay(1000);
    ESP.restart();
  }
  esp_now_set_pmk((const uint8_t *)PMK);
  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, PEER_MAC, 6);
  peer.channel = WIFI_CHANNEL;
  peer.ifidx = WIFI_IF_STA;
  peer.encrypt = true;
  memcpy(peer.lmk, LMK, 16);
  if (esp_now_add_peer(&peer) != ESP_OK) Serial.println("LOG,could not add the rocket as peer - check PEER_MAC");
  esp_now_register_recv_cb(onRecv);
}

void sendPacket(uint8_t type, uint32_t id = 0, uint8_t cmd = 0, uint8_t arg = 0, uint8_t flags = 0) {
  Packet p = {};
  p.magic = MAGIC;
  p.type = type;
  p.id = id;
  p.cmd = cmd;
  p.arg = arg;
  p.flags = flags;
  esp_now_send(PEER_MAC, (const uint8_t *)&p, sizeof p);
}

// ---------- buzzer: one beep per switch change ----------
bool buzzing = false;
uint32_t buzzStart = 0;

void buzzerOff() {
  if (passiveBuzzer) noTone(buzzerPin);
  digitalWrite(buzzerPin, buzzerActiveLow ? HIGH : LOW);   // idle level
}

void beep() {
  if (passiveBuzzer) tone(buzzerPin, toneHz);
  else digitalWrite(buzzerPin, buzzerActiveLow ? LOW : HIGH);
  buzzing = true;
  buzzStart = millis();
}

void updateBuzzer() {
  if (buzzing && millis() - buzzStart >= buzzMs) {
    buzzerOff();
    buzzing = false;
  }
}

// ---------- switches ----------
// input order: 0 ENABLE, 1 SILENT, 2 unused (no camera switch), 3..5 ARM 1..3, 6..8 DISARM 1..3
// (same as the led mask bits, kept so the Pi's line format stays the same; pin -1 = no switch)
const int IN_ENABLE = 0, IN_SILENT = 1, IN_CAMERA = 2, IN_ARM = 3, IN_DISARM = 3 + NUM_PCBS;
const int NUM_INPUTS = 3 + 2 * NUM_PCBS;
int inputPin[NUM_INPUTS];
bool inputOn[NUM_INPUTS];
uint32_t inputChanged[NUM_INPUTS];

// ENABLE as the rocket should see it. While the SILENT switch is ON, ENABLE is locked at its
// position from the moment SILENT went ON: flipping it changes nothing (no command, and the
// heartbeat keeps the locked value). SILENT OFF -> ENABLE follows its switch again.
bool enableLocked = false;               // ENABLE position when SILENT went ON
bool enableSw() { return inputOn[IN_SILENT] ? enableLocked : inputOn[IN_ENABLE]; }
bool silentSw() { return inputOn[IN_SILENT]; }
uint8_t switchMask(int first) {
  uint8_t m = 0;
  for (int i = 0; i < NUM_PCBS; i++)
    if (inputOn[first + i]) m |= 1 << i;
  return m;
}

// ---------- state ----------
bool hostSeen = false, seenRocket = false;
uint32_t lastHost = 0, lastHb = 0, lastStatus = 0, lastFromRocket = 0;
Packet rocket = {};      // latest state reported by the rocket (kept while quiet)
bool quiet = false;      // ESP-NOW quiet mode confirmed by the rocket
uint32_t localId = 0x80000000;

bool linkUp() { return seenRocket && millis() - lastFromRocket < LINK_TIMEOUT_MS; }
bool rocketKnown() { return seenRocket && (linkUp() || quiet); }
// armed PCBs as the PCBs report them; without feedback wires, as the rocket node was told
uint8_t rocketArmedMask() { return rocket.feedback >= 0 ? (uint8_t)rocket.feedback : rocket.armed; }

const char *cmdName(uint8_t c) {
  switch (c) {
    case C_ARM: return "ARM";
    case C_DISARM: return "DISARM";
    case C_ENABLE: return "ENABLE";
    case C_CAMERA: return "CAMERA";
    default: return "QUIET";
  }
}

// ---------- commands: a small queue, one in flight at a time ----------
const int QUEUE_SIZE = 8;
Cmd queue[QUEUE_SIZE];
int queueHead = 0, queueCount = 0;

struct {
  bool active;
  Cmd c;
  uint8_t tries;
  uint32_t started, lastTry;
} pending;

void report(const Cmd &c, const char *result, int armed, uint8_t tries = 0, uint32_t ms = 0) {
  Serial.printf("ACK,%lu,%s,%u,%s,%u,%lu,%d\n", (unsigned long)c.id, cmdName(c.cmd), c.arg, result, tries,
                (unsigned long)ms, armed);
}

void trySend() {
  pending.tries++;
  pending.lastTry = millis();
  sendPacket(P_CMD, pending.c.id, pending.c.cmd, pending.c.arg);
}

void finish(const char *result, int armed) {
  report(pending.c, result, armed, pending.tries, millis() - pending.started);
  pending.active = false;
}

// checks that can be done here, before anything is sent
const char *refusal(const Cmd &c) {
  if (c.cmd == C_ARM && !enableSw()) return "REFUSED_ENABLE";
  if (c.cmd == C_ARM && !quiet && !linkUp()) return "REFUSED_LINK";
  if (c.cmd == C_QUIET && c.arg) {
    if (!enableSw() || !linkUp() || !(rocket.flags & F_ENABLED) || (rocketArmedMask() & ALL_PCBS) != ALL_PCBS)
      return "REFUSED_NOT_READY";
  }
  return nullptr;
}

void enqueue(uint32_t id, uint8_t cmd, uint8_t arg) {
  Cmd c = {id, cmd, arg};
  const char *why = refusal(c);
  if (why) return report(c, why, rocketKnown() ? rocketArmedMask() : -1);
  if (queueCount == QUEUE_SIZE) return report(c, "QUEUE_FULL", -1);
  queue[(queueHead + queueCount++) % QUEUE_SIZE] = c;
}

void runQueue() {
  if (pending.active || !queueCount) return;
  pending.c = queue[queueHead];
  queueHead = (queueHead + 1) % QUEUE_SIZE;
  queueCount--;
  pending.active = true;
  pending.tries = 0;
  pending.started = millis();
  trySend();
}

void localCommand(uint8_t cmd, uint8_t arg, const char *reason) {
  uint32_t id = ++localId;
  Serial.printf("LOCAL,%lu,%s,%u,%s\n", (unsigned long)id, cmdName(cmd), arg, reason);
  enqueue(id, cmd, arg);
}

void onAck(const Packet &p) {
  if (!pending.active || p.id != pending.c.id) return;
  if (p.result != RES_OK) return finish("REFUSED_ROCKET", rocketArmedMask());
  bool quietOnButSwitchOff = false;
  if (pending.c.cmd == C_QUIET) {
    quiet = pending.c.arg;
    quietOnButSwitchOff = quiet && !silentSw();   // SILENT went OFF again while we waited for the ACK
    Serial.printf("LOG,ESP-NOW quiet mode %s\n", quiet ? "ON - no heartbeats until SILENT is OFF" : "OFF");
  }
  finish("OK", rocketArmedMask());
  if (quietOnButSwitchOff) {
    quiet = false;
    localCommand(C_QUIET, 0, "SILENT switch is OFF");
  }
}

// ---------- signal strength + temperature (only after STREAM,1) ----------
const uint32_t RSSI_REPORT_MS = 100;
const uint32_t TEMP_REPORT_MS = 1000;
bool streamOn = false;
int32_t rssiSum = 0;
int rssiCount = 0;
int8_t rssiMin = 0, rssiMax = RSSI_NONE;
uint32_t lastRssiReport = 0, lastTempReport = 0;

void addRssi(int8_t rssi) {
  if (rssi == RSSI_NONE) return;
  rssiSum += rssi;
  rssiCount++;
  if (rssi < rssiMin) rssiMin = rssi;
  if (rssi > rssiMax) rssiMax = rssi;
}

// RSSI,<average dBm>,<weakest>,<strongest>,<packets>   or   RSSI,,,,0 when nothing arrived
void reportRssi() {
  if (millis() - lastRssiReport < RSSI_REPORT_MS) return;
  lastRssiReport = millis();
  if (streamOn) {
    if (rssiCount) Serial.printf("RSSI,%.1f,%d,%d,%d\n", (float)rssiSum / rssiCount, rssiMin, rssiMax, rssiCount);
    else Serial.println("RSSI,,,,0");
  }
  rssiSum = 0;
  rssiCount = 0;
  rssiMin = 0;
  rssiMax = RSSI_NONE;
}

void reportTemp() {
  if (millis() - lastTempReport < TEMP_REPORT_MS) return;
  lastTempReport = millis();
  if (!streamOn) return;
  Serial.printf("TEMP,%.1f,", temperatureRead());
  if (linkUp() && rocket.temp10 != TEMP_NONE) Serial.printf("%.1f", rocket.temp10 / 10.0f);
  Serial.println();
}

// ---------- host lines: heartbeat and data stream only, no commands ----------
char line[64];
size_t lineLen = 0;

void handleHostLine(char *s) {
  // host (re)connected: repeat READY, the one from boot is lost while nobody listens on USB
  if (!hostSeen || millis() - lastHost >= HOST_TIMEOUT_MS) Serial.printf("READY,%s\n", WiFi.macAddress().c_str());
  hostSeen = true;
  lastHost = millis();
  if (strcmp(s, "HB") == 0) return;
  if (strcmp(s, "STREAM,1") == 0 || strcmp(s, "STREAM,0") == 0) {
    streamOn = s[7] == '1';
    return;
  }
  Serial.printf("LOG,ignored from host (commands come from the switches only): %s\n", s);
}

// ---------- SILENT OFF vs. a lost switch ground ----------
// If the ground wire shared by the switches comes loose, every switch reads OFF at the same moment.
// SILENT OFF would then end quiet mode and unlock ENABLE (now OFF) -> the rocket disarms. So
// SILENT OFF only takes effect after SILENT_OFF_HOLD_MS, and only if no other switch went OFF
// around the same time; otherwise it counts as a wiring fault and SILENT stays ON (rocket quiet,
// ENABLE locked) until the switches read normally again (SILENT ON).
const uint32_t SILENT_OFF_HOLD_MS = 300;
bool silentOffPending = false;
uint32_t silentOffAt = 0;
bool switchFault = false;
uint32_t inputOffAt[NUM_INPUTS];         // when each switch last went OFF

void silentOffNow() {
  inputOn[IN_SILENT] = false;
  inputChanged[IN_SILENT] = millis();
  beep();
  if (quiet) {
    quiet = false;                        // heartbeats again right away; they end the rocket's quiet mode too
    localCommand(C_QUIET, 0, "SILENT switch OFF");
  }
  // ENABLE follows its switch again: a change made while locked takes effect now
  if (inputOn[IN_ENABLE] != enableLocked)
    localCommand(C_ENABLE, inputOn[IN_ENABLE],
                 inputOn[IN_ENABLE] ? "SILENT OFF - ENABLE switch is ON" : "SILENT OFF - ENABLE switch is OFF - disarm all");
}

void checkSilentOff() {
  if (!silentOffPending || millis() - silentOffAt < SILENT_OFF_HOLD_MS) return;
  silentOffPending = false;
  if (digitalRead(inputPin[IN_SILENT]) == LOW) return;   // SILENT is ON again: nothing happened
  for (int i = 0; i < NUM_INPUTS; i++) {
    if (i == IN_SILENT || inputPin[i] < 0 || inputOn[i]) continue;
    // another switch went OFF during the hold time, or shortly before SILENT: lost ground
    bool after = inputOffAt[i] && (int32_t)(inputOffAt[i] - silentOffAt) >= 0;
    bool justBefore = inputOffAt[i] && silentOffAt - inputOffAt[i] <= SILENT_OFF_HOLD_MS + DEBOUNCE_MS;
    if (after || justBefore) {
      switchFault = true;
      Serial.printf("LOG,SILENT and %s went OFF together - switch ground lost? Ignored: the rocket stays "
                    "quiet with ENABLE locked. Fix the wiring; SILENT OFF works again once the switches "
                    "read normally\n", i == IN_ENABLE ? "ENABLE" : "other switches");
      return;
    }
  }
  silentOffNow();
}

void checkSwitches() {
  checkSilentOff();
  for (int i = 0; i < NUM_INPUTS; i++) {
    if (inputPin[i] < 0) continue;
    bool on = digitalRead(inputPin[i]) == LOW;
    if (i == IN_SILENT && inputOn[IN_SILENT]) {
      if (on) {                           // SILENT reads ON: a pending OFF or a fault is over
        silentOffPending = false;
        if (switchFault) Serial.println("LOG,switches read normally again - SILENT OFF works again");
        switchFault = false;
      } else if (!switchFault && !silentOffPending && millis() - inputChanged[i] > DEBOUNCE_MS) {
        silentOffPending = true;          // decided in checkSilentOff() after the hold time
        silentOffAt = millis();
      }
      continue;
    }
    if (on == inputOn[i] || millis() - inputChanged[i] <= DEBOUNCE_MS) continue;
    inputOn[i] = on;
    inputChanged[i] = millis();
    if (!on) inputOffAt[i] = millis();
    beep();

    if (i == IN_ENABLE) {
      if (inputOn[IN_SILENT]) {           // locked by SILENT: the flip is cancelled
        Serial.printf("LOG,ENABLE switch %s ignored - SILENT is ON, ENABLE stays %s\n", on ? "ON" : "OFF",
                      enableLocked ? "ON" : "OFF");
      } else {
        localCommand(C_ENABLE, on, on ? "ENABLE switch ON" : "ENABLE switch OFF - disarm all");
      }
    } else if (i == IN_SILENT) {
      // only SILENT ON arrives here; SILENT OFF goes through checkSilentOff()
      enableLocked = inputOn[IN_ENABLE];  // ENABLE is locked from now on
      localCommand(C_QUIET, 1, "SILENT switch ON");
    } else if (on && i < IN_DISARM) {     // ARM n flipped ON
      int n = i - IN_ARM;
      char why[24];
      snprintf(why, sizeof why, "ARM %d switch ON", n + 1);
      localCommand(C_ARM, 1 << n, why);
    } else if (on) {                      // DISARM n flipped ON
      int n = i - IN_DISARM;
      if (inputOn[IN_SILENT]) {           // no disarming while SILENT is ON (the rocket refuses it too)
        Serial.printf("LOG,DISARM %d switch ignored - SILENT is ON (SILENT OFF first, then flip DISARM again)\n", n + 1);
      } else {
        char why[24];
        snprintf(why, sizeof why, "DISARM %d switch ON", n + 1);
        localCommand(C_DISARM, 1 << n, why);
      }
    }
  }
}

// light of each switch on the ground control page: ON once the rocket confirms the state that
// switch asks for (sent in the ST line, no LEDs on this board)
uint16_t ledMask() {
  if (!rocketKnown()) return 0;
  uint8_t armed = rocketArmedMask();
  uint16_t m = 0;
  if (inputOn[IN_ENABLE] && (rocket.flags & F_ENABLED)) m |= 1 << IN_ENABLE;
  if (inputOn[IN_SILENT] && quiet) m |= 1 << IN_SILENT;
  for (int n = 0; n < NUM_PCBS; n++) {
    if (inputOn[IN_ARM + n] && (armed & (1 << n))) m |= 1 << (IN_ARM + n);
    if (inputOn[IN_DISARM + n] && !(armed & (1 << n))) m |= 1 << (IN_DISARM + n);
  }
  return m;
}

void setup() {
  Serial.begin(115200);
  pinMode(buzzerPin, OUTPUT);
  buzzerOff();

  inputPin[IN_ENABLE] = ENABLE_PIN;
  inputPin[IN_SILENT] = SILENT_PIN;
  inputPin[IN_CAMERA] = -1;   // no camera switch: the cameras follow PCB 1
  for (int n = 0; n < NUM_PCBS; n++) {
    inputPin[IN_ARM + n] = ARM_PINS[n];
    inputPin[IN_DISARM + n] = DISARM_PINS[n];
  }
  for (int i = 0; i < NUM_INPUTS; i++)
    if (inputPin[i] >= 0) pinMode(inputPin[i], INPUT_PULLUP);
  delay(20);
  for (int i = 0; i < NUM_INPUTS; i++) {
    inputOn[i] = inputPin[i] >= 0 && digitalRead(inputPin[i]) == LOW;   // starting positions don't send commands
    inputChanged[i] = 0;
  }
  enableLocked = inputOn[IN_ENABLE];   // SILENT already ON at power-up: ENABLE locked where it is

  rxQueue = xQueueCreate(16, sizeof(RxItem));
  setupEspNow();
  Serial.printf("READY,%s\n", WiFi.macAddress().c_str());
}

void loop() {
  // lines from the host
  while (Serial.available()) {
    char ch = Serial.read();
    if (ch == '\r') continue;
    if (ch == '\n') {
      line[lineLen] = 0;
      if (lineLen) handleHostLine(line);
      lineLen = 0;
    } else if (lineLen < sizeof(line) - 1) {
      line[lineLen++] = ch;
    }
  }

  checkSwitches();

  // packets from the rocket
  RxItem item;
  while (xQueueReceive(rxQueue, &item, 0) == pdTRUE) {
    const Packet &p = item.p;
    addRssi(item.rssi);
    seenRocket = true;
    lastFromRocket = millis();
    if (p.type == P_ST || p.type == P_ACK) rocket = p;
    if (p.type == P_ACK) onAck(p);
  }

  uint32_t now = millis();

  if (pending.active && now - pending.lastTry >= RETRY_MS) {
    if (pending.tries >= MAX_TRIES) finish("NO_REPLY", rocketKnown() ? rocketArmedMask() : -1);
    else trySend();
  }
  runQueue();

  // heartbeat (carries the ENABLE switch) only while not quiet and someone is in control
  bool hostAlive = hostSeen && now - lastHost < HOST_TIMEOUT_MS;
  bool anySwitch = false;
  for (int i = 0; i < NUM_INPUTS; i++) anySwitch |= inputOn[i];
  if (!quiet && (hostAlive || anySwitch) && now - lastHb >= HB_MS) {
    lastHb = now;
    sendPacket(P_HB, 0, 0, 0, enableSw() ? F_ENABLED : 0);
  }

  if (now - lastStatus >= STATUS_MS) {
    lastStatus = now;
    bool known = rocketKnown();
    Serial.printf("ST,%d,%d,%d,%d,%d,%d,%d,%d,%d,%u,%u,%u\n", linkUp(), known ? rocket.armed : -1,
                  known ? rocket.feedback : -1, known ? (rocket.flags & F_ENABLED ? 1 : 0) : -1, quiet,
                  known ? (rocket.flags & F_CAMERAS ? 1 : 0) : -1, inputOn[IN_ENABLE], silentSw(), -1,   // real ENABLE position; -1: no camera switch
                  switchMask(IN_ARM), switchMask(IN_DISARM), ledMask());
  }

  // the host asked for the stream and went away -> stop, so the next program isn't flooded
  if (streamOn && !hostAlive) streamOn = false;
  reportRssi();
  reportTemp();

  updateBuzzer();
}
