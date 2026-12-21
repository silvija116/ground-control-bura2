'use strict';
// =============== GROUND STATION SERVER (Raspberry Pi) ===============
// Talks to ESP32 #1 over USB, which sends the commands over ESP-NOW to the
// rocket node that drives the arming PCBs.
//
//   browser --socket.io--> Pi --USB--> #1 --ESP-NOW--> rocket --> arming PCBs
//
// Safety:
//   - ARM needs two steps: "unlock" (valid ARM_UNLOCK_MS) then "ARM", both links must be up
//     and all arm switches on #1 must be ON
//   - DISARM is always allowed
//   - the Pi heartbeats #1 every HB_MS; if this process dies (and no arm switch is ON)
//     the rocket hears nothing and disarms itself
//
// Run:  GS_SERIAL=/dev/ttyUSB0 node server.js   then open http://<pi-ip>:3000/

const http = require('http').createServer(handler);
const fs = require('fs');
const path = require('path');
const io = require('socket.io')(http);
const { SerialPort, ReadlineParser } = require('serialport');

// ---------- settings ----------
const WEB_PORT = +process.env.GS_WEB_PORT || 3000;
const SERIAL_PATH = process.env.GS_SERIAL || '/dev/ttyUSB0';   // better: /dev/serial/by-id/...
const BAUD = 115200;
// true for #1 boards without a USB-serial chip (ESP32-S2/S3/C3 on their own USB port): they only
// send serial output while DTR is on, and RTS stays on too: DTR on with RTS off, then both off (port
// closed) is the upload tool's reset sequence and reboots them into the bootloader.
// Set GS_NATIVE_USB=0 for a classic ESP32 (DTR/RTS on would reset it).
const NATIVE_USB = process.env.GS_NATIVE_USB !== '0';
const HB_MS = 250;
const LINK_TIMEOUT_MS = 1500;   // no ST line from #1 -> link1 down
const CMD_TIMEOUT_MS = 3000;    // #1 always answers within ~1 s
const ARM_UNLOCK_MS = 10000;
const RETRY_MS = 3000;
const SILENT_MS = 3000;   // #1 prints ST every 250 ms; silence = dead port handle, reopen it
const MAX_COMMANDS = 50;
const MAX_LOG = 300;
const LOG_FILE = path.join(__dirname, 'ground-log.txt');

http.listen(WEB_PORT);
console.log(`Ground station on http://localhost:${WEB_PORT}/  (serial ${SERIAL_PATH})`);

function handler(req, res) {
  fs.readFile(path.join(__dirname, 'public', 'index.html'), function (err, data) {
    if (err) {
      res.writeHead(404, { 'Content-Type': 'text/html' });
      return res.end('404 Not Found');
    }
    res.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8' });
    res.end(data);
  });
}

// ---------- state ----------
const state = {
  serial: { path: SERIAL_PATH, open: false, error: null },
  mac1: null,
  link1: false,
  link2: false,          // #1 <-> rocket over ESP-NOW
  armed: null,           // null = unknown
  feedback: null,        // null = no feedback wires / unknown
  switchesOn: null,      // arm switches on #1 that are ON
  switchesTotal: null,
  unlockedUntil: 0,
};
let lastStatus = 0;
let port = null;
let nextId = Math.floor(Date.now() / 1000);   // keeps growing across restarts
const commands = [];
const logLines = [];

// ---------- helpers ----------
function addLog(node, text) {
  const entry = { time: Date.now(), node, text };
  logLines.push(entry);
  if (logLines.length > MAX_LOG) logLines.shift();
  io.emit('log', entry);
  console.log(`${node.padEnd(6)} ${text}`);
  fs.appendFile(LOG_FILE, `${new Date(entry.time).toISOString()}\t${node}\t${text}\n`, () => {});
}

// unlock time is sent as "ms left" so the browser's clock does not matter
function publicState() {
  return { ...state, unlockMs: Math.max(0, state.unlockedUntil - Date.now()) };
}

function emitState() {
  io.emit('state', publicState());
}

function linksUp() {
  return state.link1 && state.link2;
}

function switchesAllOn() {
  return state.switchesTotal !== null && state.switchesOn === state.switchesTotal;
}

// null when ARM is allowed, otherwise the reason
function armBlocked() {
  if (!linksUp()) return 'not every link is up';
  if (!switchesAllOn()) return `arm switches ${state.switchesOn ?? '?'}/${state.switchesTotal ?? '?'} ON`;
  return null;
}

function update(changes) {
  const labels = { link1: 'link Pi-#1', link2: 'link #1-rocket' };
  for (const [k, v] of Object.entries(changes)) {
    if (state[k] === v) continue;
    if (labels[k]) addLog('server', `${labels[k]} ${v ? 'UP' : 'DOWN'}`);
    if (k === 'switchesOn' && v !== null) addLog('server', `arm switches ${v}/${changes.switchesTotal ?? state.switchesTotal} ON`);
    if (k === 'armed') addLog('server', `rocket is ${v === null ? 'UNKNOWN' : v ? 'ARMED' : 'SAFE'}`);
    if (k === 'feedback' && v !== null) addLog('server', `arming PCB reports ${v ? 'ARMED' : 'SAFE'}`);
    state[k] = v;
  }
  emitState();
}

function bit(s) {
  return s === '-1' ? null : s === '1';
}

// ---------- lines from #1 ----------
function onLine(raw) {
  const line = raw.trim();
  if (!line) return;
  const f = line.split(',');

  switch (f[0]) {
    case 'ST':
      lastStatus = Date.now();
      update({ link1: true, link2: f[1] === '1', armed: bit(f[2]), feedback: bit(f[3]), switchesTotal: +f[5], switchesOn: +f[4] });
      break;

    case 'ACK': {
      const [, id, cmd, result, tries, ms, armed] = f;
      const c = commands.find((x) => x.id === +id);
      if (c) {
        Object.assign(c, { status: result, tries: +tries, rtt: +ms, done: Date.now() });
        io.emit('command', c);
      }
      addLog('#1', `${cmd} id=${id} -> ${result} (${tries} tries, ${ms} ms)`);
      if (result === 'OK') update({ armed: armed === '1' });
      break;
    }

    case 'LOCAL': {
      // command started by the arm switches on #1
      const c = { id: +f[1], cmd: f[2], who: f[3], status: 'sent', sent: Date.now(), tries: 0, rtt: null };
      commands.unshift(c);
      if (commands.length > MAX_COMMANDS) commands.pop();
      io.emit('command', c);
      addLog('#1', `${c.cmd} id=${c.id} from ${c.who}`);
      break;
    }

    case 'READY':
      state.mac1 = f[1];
      addLog('#1', `ready, MAC ${f[1]}`);
      emitState();
      break;

    case 'LOG':
      addLog('#1', f.slice(1).join(','));
      break;

    default:
      addLog('#1', line);
  }
}

// ---------- serial port ----------
function openPort() {
  const sp = new SerialPort({ path: SERIAL_PATH, baudRate: BAUD, autoOpen: false });
  sp.pipe(new ReadlineParser({ delimiter: '\n' })).on('data', (line) => {
    sp.lastData = Date.now();
    onLine(line);
  });

  sp.on('open', () => {
    sp.set({ dtr: NATIVE_USB, rts: NATIVE_USB });   // see NATIVE_USB above
    sp.lastData = Date.now();
    port = sp;
    state.serial = { path: SERIAL_PATH, open: true, error: null };
    addLog('server', `#1 connected on ${SERIAL_PATH}`);
    emitState();
  });
  sp.on('close', () => reopenPort(sp, 'disconnected'));
  sp.on('error', (err) => reopenPort(sp, err.message));
  sp.open((err) => {
    if (err) {
      if (state.serial.error !== err.message) addLog('server', `#1 not available: ${err.message}`);
      state.serial = { path: SERIAL_PATH, open: false, error: err.message };
      emitState();
      setTimeout(openPort, RETRY_MS);
    }
  });
}

// A #1 that resets on its own USB port (ESP32-S2) re-enumerates, and the old handle can
// stay open without an error, so a silent port is closed and reopened too.
function reopenPort(sp, reason) {
  if (sp.dead) return;
  sp.dead = true;
  if (port === sp) port = null;
  state.serial = { path: SERIAL_PATH, open: false, error: reason };
  addLog('server', `#1 ${reason}, reopening`);
  emitState();
  sp.removeAllListeners('close');
  if (sp.isOpen) sp.close(() => {});
  setTimeout(openPort, RETRY_MS);
}

openPort();

function writeLine(text) {
  if (!port || !port.isOpen) return false;
  port.write(text + '\n');
  return true;
}

setInterval(() => writeLine('HB'), HB_MS);

setInterval(() => {
  const now = Date.now();
  if (port && now - port.lastData > SILENT_MS) reopenPort(port, 'silent for 3 s');
  if (state.link1 && now - lastStatus > LINK_TIMEOUT_MS)
    update({ link1: false, link2: false, armed: null, feedback: null, switchesOn: null, switchesTotal: null });

  for (const c of commands) {
    if (c.status === 'sent' && now - c.sent > CMD_TIMEOUT_MS) {
      c.status = 'NO_REPLY_1';
      io.emit('command', c);
      addLog('server', `${c.cmd} id=${c.id} -> no answer from #1`);
    }
  }
}, 250);

// ---------- commands ----------
function sendCommand(cmd, who) {
  const c = { id: ++nextId, cmd, who, status: 'sent', sent: Date.now(), tries: 0, rtt: null };
  if (!writeLine(`CMD,${c.id},${cmd}`)) return '#1 is not connected';
  commands.unshift(c);
  if (commands.length > MAX_COMMANDS) commands.pop();
  io.emit('command', c);
  addLog('server', `${cmd} id=${c.id} sent (from ${who})`);
  return null;
}

// ---------- browser ----------
io.on('connection', (socket) => {
  const who = socket.handshake.address;
  socket.emit('snapshot', { state: publicState(), commands, log: logLines });

  socket.on('unlock', () => {
    if (armBlocked()) return socket.emit('cmdError', `Cannot unlock: ${armBlocked()}`);
    state.unlockedUntil = Date.now() + ARM_UNLOCK_MS;
    addLog('server', `arming unlocked for ${ARM_UNLOCK_MS / 1000} s (by ${who})`);
    emitState();
  });

  socket.on('lock', () => {
    state.unlockedUntil = 0;
    emitState();
  });

  socket.on('command', (cmd) => {
    let err = null;
    if (cmd === 'DISARM') {
      err = sendCommand('DISARM', who);
    } else if (cmd === 'ARM') {
      if (Date.now() > state.unlockedUntil) err = 'Unlock arming first';
      else if (armBlocked()) err = `Cannot arm: ${armBlocked()}`;
      else {
        state.unlockedUntil = 0;   // one ARM per unlock
        emitState();
        err = sendCommand('ARM', who);
      }
    } else {
      err = 'Unknown command';
    }
    if (err) socket.emit('cmdError', err);
  });
});
