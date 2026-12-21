'use strict';
// =============== GROUND STATION CONTROLLER SERVER ===============
// One server for both radios in the ground station enclosure:
//   - CATS telemetry radio module (STM32G071, receive-only) on a UART     TLM_PORT
//     (Pi GPIO UART /dev/ttyAMA0, or a USB-UART adapter). This server sets it up as a receiver
//     and decodes its frames itself - no ESP in between.
//   - ESP-NOW station #1  (gs_node1_station: arming switches, link to the rocket)  ESP_PORT
// Serves the controller monitor (public/ground.html), records telemetry-log.csv and
// espnow-log.csv, and feeds the read-only phone page (station_server.js).
// DISPLAY ONLY: it sends no commands to the rocket. Everything is commanded with the switches on #1.
//
// Run:  node ground_server.js   then open http://localhost:3000/
//   TLM_SOURCE                     module (default): bare CATS radio module on TLM_PORT
//                                  cats-gs: official CATS Ground Station (ESP32-S2) on USB at TLM_PORT
//   TLM_PORT                       radio module UART (default /dev/ttyAMA0) or the Ground Station's USB port
//   TLM_LINK_PHRASE                link phrase, exactly as set on the flight computer
//   TLM_MODE                       0 = unidirectional (default), 1 = bidirectional (CATS testing mode)
//   ESP_PORT                       #1 (COM10 by default, /dev/serial/by-id/... on the Pi)
//   ESP_NATIVE_USB                 0 for a classic ESP32 with a USB-serial chip
//   GROUND_HOST / GROUND_WEB_PORT  127.0.0.1 = only this computer; port (default 3000)
//   On the Pi: pi/start_telemetry.sh sets all of these from telemetry.env.

const http = require('http').createServer(handler);
const fs = require('fs');
const path = require('path');
const io = require('socket.io')(http);
const { SerialPort, ReadlineParser } = require('serialport');

// ---------- settings ----------
const BAUD = 115200;
const RETRY_MS = 3000;
const HB_MS = 250;             // #1 only heart-beats the rocket while it hears from us
const ASK_MS = 1000;           // repeat "STREAM,1" in case #1 restarted
const STATION_SILENT_MS = 3000;   // #1 prints ST every 250 ms; silence = dead port handle, reopen it
const TLM_HISTORY = 3000;      // telemetry packets kept for a reloaded page
const RSSI_HISTORY = 600;      // signal strength readings kept (60 s)
const EVENTS = 200;
const TLM_CSV = path.join(__dirname, 'telemetry-log.csv');
const ESPNOW_CSV = path.join(__dirname, 'espnow-log.csv');
const STATES = ['INVALID', 'CALIB', 'READY', 'THRUST', 'COAST', 'DROGUE', 'MAIN', 'DOWN'];
const ERRORS = ['no config', 'log full', 'filter error', 'overheating', 'continuity error', 'calibration error'];
const NUM_PCBS = 3;

// nativeUsb: true for boards without a USB-serial chip (ESP32-S2/S3/C3 on their own USB port).
// They only send serial output while DTR is on, and RTS stays on too: DTR on with RTS off, then both
// off (port closed) is the upload tool's reset sequence and reboots them into the bootloader.
// Classic ESP32 boards need both off or they reset.
// the radio module speaks binary frames, not lines; a UART has no USB lines to set
// Telemetry comes either from a bare CATS radio module on a UART (TLM_SOURCE=module, default),
// or from an official CATS Ground Station on USB, which prints one text line per packet (TLM_SOURCE=cats-gs).
// spelling doesn't matter: cats-gs, cats_gs, CATS GS, gs, ground-station ... all mean the Ground Station
const TLM_SOURCE_RAW = (process.env.TLM_SOURCE || 'module').trim().toLowerCase().replace(/[\s_]+/g, '-');
const TLM_SOURCE = ['cats-gs', 'catsgs', 'gs', 'ground-station', 'groundstation'].includes(TLM_SOURCE_RAW) ? 'cats-gs' : 'module';
if (!['module', 'cats-gs'].includes(TLM_SOURCE_RAW) && TLM_SOURCE === 'module') {
  console.warn(`TLM_SOURCE="${process.env.TLM_SOURCE}" is unknown - using the radio module (use cats-gs for the CATS Ground Station)`);
}
const RECEIVER = TLM_SOURCE === 'cats-gs'
  ? { name: 'CATS GS', path: process.env.TLM_PORT || 'COM14', nativeUsb: true, onLine: groundStationLine, onOpen: () => {} }
  : { name: 'radio', path: process.env.TLM_PORT || (process.platform === 'win32' ? 'COM11' : '/dev/ttyAMA0'),
      binary: true, onData: radioData, onOpen: radioOpened };
const STATION = {
  name: '#1', path: process.env.ESP_PORT || 'COM10',
  nativeUsb: process.env.ESP_NATIVE_USB !== '0', onLine: stationLine, silentMs: STATION_SILENT_MS,
  onOpen: () => { write(STATION, 'HB'); write(STATION, 'STREAM,1'); },
};

// ---------- web server ----------
const WEB_HOST = process.env.GROUND_HOST || undefined;
const WEB_PORT = Number(process.env.GROUND_WEB_PORT) || 3000;
http.on('error', (err) => {
  if (err.code !== 'EADDRINUSE') throw err;
  console.error(`Port ${WEB_PORT} is already in use - another server is still running.`);
  console.error(`Stop it with:  pkill -f '_server.js'`);
  process.exit(1);
});
http.listen(WEB_PORT, WEB_HOST);
console.log(`Ground control at http://localhost:${WEB_PORT}/` +
  (WEB_HOST && WEB_HOST !== '0.0.0.0' ? ` (listening on ${WEB_HOST} only)` : ''));

const CHART_JS = path.join(__dirname, 'node_modules', 'chart.js', 'dist', 'chart.umd.js');
const CHART_JS_CDN = 'https://cdn.jsdelivr.net/npm/chart.js@4.4.1/dist/chart.umd.min.js';
const STATIC = { '/cyber.css': 'text/css', '/cyber.js': 'text/javascript' };

function handler(req, res) {
  const url = new URL(req.url, 'http://x').pathname;
  if (url === '/chart.js') {
    if (!fs.existsSync(CHART_JS)) {
      res.writeHead(302, { Location: CHART_JS_CDN });   // not installed here (npm install chart.js)
      return res.end();
    }
    res.writeHead(200, { 'Content-Type': 'text/javascript' });
    return fs.createReadStream(CHART_JS).pipe(res);
  }
  if (STATIC[url]) {
    // no-cache: the browser asks again every load, so a deploy is never hidden by an old copy
    res.writeHead(200, { 'Content-Type': STATIC[url] + '; charset=utf-8', 'Cache-Control': 'no-cache' });
    return fs.createReadStream(path.join(__dirname, 'public', url)).pipe(res);
  }
  if (url === '/telemetry-log.csv' || url === '/espnow-log.csv') {
    res.writeHead(200, {
      'Content-Type': 'text/csv; charset=utf-8',
      'Content-Disposition': `attachment; filename="${url.slice(1)}"`,
    });
    return fs.createReadStream(url === '/telemetry-log.csv' ? TLM_CSV : ESPNOW_CSV).pipe(res);
  }
  if (url !== '/') {
    res.writeHead(404, { 'Content-Type': 'text/plain' });
    return res.end('Not found');
  }
  fs.readFile(path.join(__dirname, 'public', 'ground.html'), (err, data) => {
    if (err) {
      res.writeHead(404, { 'Content-Type': 'text/plain' });
      return res.end('ground.html missing');
    }
    res.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8', 'Cache-Control': 'no-cache' });
    res.end(data);
  });
}

// ---------- CSV files (a file with an older column layout is renamed, not mixed) ----------
const TLM_HEADER = 'time,link,state,fc_time_s,errors,lat,lon,altitude_m,velocity_ms,accel_ms2,battery_v,pyro1,pyro2,testing,lq,rssi,snr,raw';
const ESPNOW_HEADER = 'time,rssi_dbm,rssi_weakest,rssi_strongest,packets,link,quiet,rocket_enabled,armed_mask,' +
  'pcb1_armed,pcb2_armed,pcb3_armed,feedback_mask,cameras_recording,enable_switch,silent_switch,camera_switch,' +
  'arm_switches,disarm_switches,led_mask,temp_station_c,temp_rocket_c,temp_pi_c';

function prepareCsv(file, header) {
  if (fs.existsSync(file)) {
    const first = fs.readFileSync(file, 'utf8').split('\n', 1)[0];
    if (first === header) return;
    const old = file.replace(/\.csv$/, `-old-${new Date().toISOString().replace(/[:.]/g, '-')}.csv`);
    fs.renameSync(file, old);
    console.log(`${path.basename(file)} had other columns, kept as ${path.basename(old)}`);
  }
  fs.writeFileSync(file, header + '\n');
}
prepareCsv(TLM_CSV, TLM_HEADER);
prepareCsv(ESPNOW_CSV, ESPNOW_HEADER);

// one CSV field: text with a comma, quote or line break (e.g. the Ground Station's raw line) is
// quoted, so it stays one column
const csv = (v) => {
  if (v === null || v === undefined) return '';
  if (typeof v === 'boolean') return +v;
  const s = String(v);
  return /[",\r\n]/.test(s) ? '"' + s.replace(/"/g, '""') + '"' : s;
};
const appendCsv = (file, values) => fs.appendFile(file, values.map(csv).join(',') + '\n', () => {});

// ---------- state ----------
const ports = { receiver: false, station: false };
const tlmHistory = [];
const rssiHistory = [];
const events = [];
let radio = null;
let gnss = null;
let version = null;
let temp = { time: 0, station: null, rocket: null, pi: null };   // °C: #1 chip, rocket chip, Raspberry Pi
// arming / link state as #1 reports it; null = not known
let status = {
  time: 0, link: false, armed: null, feedback: null, enabled: null, quiet: false,
  cameras: null, enableSwitch: null, silentSwitch: null, cameraSwitch: null, armSwitches: null, disarmSwitches: null,
  leds: null,
};

function event(source, text, level = 'info') {
  const e = { time: Date.now(), source, text, level };
  events.push(e);
  if (events.length > EVENTS) events.shift();
  io.emit('event', e);
  console.log(`${source.padEnd(9)} ${text}`);
}

const pcbList = (mask) => {
  const list = [];
  for (let i = 0; i < NUM_PCBS; i++) if (mask & (1 << i)) list.push(i + 1);
  return list.length === NUM_PCBS ? 'all PCBs' : 'PCB ' + list.join(', ');
};

// ---------- CATS telemetry radio module (STM32G071) ----------
// UART frames both ways: [opcode][length 0..16][data...][CRC8 over everything before]
// (CATS telemetry_reg). CRC8: polynomial 0x31, start 0. The link phrase is sent as its CRC-32.
const OP = {
  DIRECTION: 0x10, PA_GAIN: 0x11, MODE: 0x13, LINK_PHRASE: 0x15, ENABLE: 0x20, DISABLE: 0x21,
  RX: 0x31, INFO: 0x32, GNSS_LOC: 0x40, GNSS_TIME: 0x41, GNSS_INFO: 0x42, TEMP_INFO: 0x50, VERSION: 0x60,
};
const RX_OPS = new Set([OP.RX, OP.INFO, OP.GNSS_LOC, OP.GNSS_TIME, OP.GNSS_INFO, OP.TEMP_INFO, OP.VERSION]);
const DIRECTION_RX = 1;
const LINK_PHRASE = process.env.TLM_LINK_PHRASE || '';
const RADIO_MODE = Number(process.env.TLM_MODE) || 0;
const RADIO_SETUP_DELAY_MS = 1500;   // let the module finish booting if it was powered with the Pi
const RADIO_SILENT_MS = 30000;       // nothing at all from the module this long -> set it up again

function crc8(buf) {
  let c = 0;
  for (const b of buf) {
    c ^= b;
    for (let i = 0; i < 8; i++) c = c & 0x80 ? ((c << 1) ^ 0x31) & 0xff : (c << 1) & 0xff;
  }
  return c;
}

function crc32(buf) {   // standard CRC-32 (zlib)
  let c = 0xffffffff;
  for (const b of buf) {
    c ^= b;
    for (let i = 0; i < 8; i++) c = c & 1 ? (c >>> 1) ^ 0xedb88320 : c >>> 1;
  }
  return (c ^ 0xffffffff) >>> 0;
}

function radioSend(op, data = []) {
  const out = Buffer.alloc(data.length + 3);
  out[0] = op;
  out[1] = data.length;
  Buffer.from(data).copy(out, 2);
  out[out.length - 1] = crc8(out.subarray(0, out.length - 1));
  if (RECEIVER.port && RECEIVER.port.isOpen) RECEIVER.port.write(out);
}

// same order and pauses as the CATS ground station
let setupTimers = [];
function setupRadio(reason) {
  setupTimers.forEach(clearTimeout);
  event('radio', `setting up the telemetry module as receiver (${reason})`);
  if (!LINK_PHRASE) event('radio', 'TLM_LINK_PHRASE is empty - the module will not receive anything', 'bad');
  const phrase = Buffer.alloc(4);
  phrase.writeUInt32LE(crc32(Buffer.from(LINK_PHRASE)));
  const steps = [
    () => radioSend(OP.DISABLE),
    () => radioSend(OP.DIRECTION, [DIRECTION_RX]),
    () => radioSend(OP.MODE, [RADIO_MODE]),
    () => radioSend(OP.PA_GAIN, [0]),
    () => LINK_PHRASE && radioSend(OP.LINK_PHRASE, [...phrase]),
    () => { radioSend(OP.DIRECTION, [DIRECTION_RX]); radioSend(OP.ENABLE); },
  ];
  setupTimers = steps.map((step, i) => setTimeout(step, i * 100));
  radioSetupAt = Date.now();
}

let radioLastFrame = 0, radioSetupAt = 0, radioBadFrames = 0;

let openTimer = null;
function radioOpened() {
  version = null;
  radioSetupAt = 0;   // no silence check until the first setup has run
  clearTimeout(openTimer);
  openTimer = setTimeout(() => {
    radioSend(OP.VERSION);   // the answer also shows the UART wiring works
    setupRadio('port opened');
  }, RADIO_SETUP_DELAY_MS);
}

// frame parser: opcode, length, data, CRC; a frame interrupted for 100 ms is dropped
const parser = { state: 'op', buf: Buffer.alloc(18), len: 0, idx: 0, last: 0 };
function radioData(chunk) {
  for (const ch of chunk) {
    const now = Date.now();
    if (parser.state !== 'op' && now - parser.last > 100) parser.state = 'op';
    parser.last = now;
    switch (parser.state) {
      case 'op':
        if (RX_OPS.has(ch)) {
          parser.buf[0] = ch;
          parser.state = 'len';
        }
        break;
      case 'len':
        if (ch > 16) { parser.state = 'op'; break; }
        parser.buf[1] = parser.len = ch;
        parser.idx = 0;
        parser.state = ch ? 'data' : 'crc';
        break;
      case 'data':
        parser.buf[2 + parser.idx++] = ch;
        if (parser.idx >= parser.len) parser.state = 'crc';
        break;
      case 'crc':
        if (crc8(parser.buf.subarray(0, parser.len + 2)) === ch) radioFrame(parser.buf[0], Buffer.from(parser.buf.subarray(2, 2 + parser.len)));
        else radioBadFrames++;
        parser.state = 'op';
        break;
    }
  }
}

// the CATS flight computer's 15-byte packet: packed bit-fields, little-endian, in this order
// (verified against GCC's layout of packedRXMessage)
const PACKET_LAYOUT = [
  ['state', 3], ['timestamp', 15], ['errors', 6], ['lat', 22, true], ['lon', 22, true],
  ['altitude', 17, true], ['velocity', 10, true], ['voltage', 8], ['pyro', 2], ['testing', 1],
];
function bits(buf, off, len, signed) {
  let v = 0;
  for (let i = 0; i < len; i++) v |= ((buf[(off + i) >> 3] >> ((off + i) & 7)) & 1) << i;
  if (signed && v & (1 << (len - 1))) v -= 1 << len;
  return v;
}
function decodePacket(buf) {
  const p = {};
  let off = 0;
  for (const [name, len, signed] of PACKET_LAYOUT) {
    p[name] = bits(buf, off, len, signed);
    off += len;
  }
  if (p.velocity < -100 && p.state < 5) p.velocity += 1024;   // 10-bit overflow before apogee (as CATS does)
  return p;
}

function radioFrame(op, d) {
  radioLastFrame = Date.now();
  switch (op) {
    case OP.RX:
      if (d.length >= 15) onTelemetry(decodePacket(d), d.subarray(0, 15).toString('hex').toUpperCase());
      break;
    case OP.INFO:
      if (d.length === 3) {
        radio = { time: Date.now(), lq: d[0], rssi: d.readInt8(1), snr: d.readInt8(2) };
        io.emit('radio', radio);
      }
      break;
    case OP.GNSS_LOC:
      if (d.length === 12) {
        gnss = { ...gnss, time: Date.now(), lat: d.readFloatLE(0), lon: d.readFloatLE(4), alt: d.readInt32LE(8) };
        io.emit('gnss', gnss);
      }
      break;
    case OP.GNSS_INFO:
      if (d.length === 1) {
        gnss = { ...gnss, sats: d[0] };
        io.emit('gnss', gnss);
      }
      break;
    case OP.VERSION:
      version = d.toString('latin1').replace(/[^\x20-\x7e]/g, '').trim();
      event('radio', `telemetry module version ${version}`, 'ok');
      io.emit('version', version);
      break;
  }
}

function onTelemetry(p, raw) {
  addTelemetry({
    time: Date.now(),
    link: 1,
    state: p.state,
    stateName: STATES[p.state] || '?',
    fcTime: p.timestamp / 10,   // flight computer uptime, 0.1 s steps
    errors: p.errors,
    errorNames: ERRORS.filter((_, i) => p.errors & (1 << i)),
    lat: p.lat / 10000,
    lon: p.lon / 10000,
    altitude: p.altitude,
    velocity: p.velocity,
    voltage: p.voltage / 10,
    pyro1: (p.pyro & 1) === 1,
    pyro2: (p.pyro & 2) === 2,
    testing: p.testing === 1,
    raw,
  });
}

// The CATS telemetry has no acceleration: estimate it from the velocity change over at least
// ACCEL_WINDOW_S of flight-computer time (velocity comes in whole m/s, so a short window is noisy).
const ACCEL_WINDOW_S = 0.5;
function estimateAccel(t) {
  if (t.fcTime === null || t.fcTime === undefined) return null;
  for (let i = tlmHistory.length - 1; i >= 0; i--) {
    const old = tlmHistory[i];
    if (old.link !== t.link) continue;
    const dt = t.fcTime - old.fcTime;
    if (dt < 0 || dt > 5) return null;               // flight computer restarted, clock wrapped, or a gap
    if (dt >= ACCEL_WINDOW_S) return Math.round(((t.velocity - old.velocity) / dt) * 10) / 10;
  }
  return null;
}

// The Ground Station's USB stream has no link quality: count the packets instead. The Vega stamps
// every packet (Ts) and sends GS_RATE_HZ per second, so the Ts span of the last GS_LQ_WINDOW_MS says
// how many packets were sent, and LQ = received / sent. No packet in the window = 0 %.
const GS_RATE_HZ = Number(process.env.TLM_RATE_HZ) || 10;
const GS_LQ_WINDOW_MS = 3000;
let gsRecent = [];        // { at: arrival time, ts: Vega time }
let gsSeen = false;
let gsInfo = null;        // { at, lq, rssi, snr } from a patched Ground Station, see GS_LINE
if (TLM_SOURCE === 'cats-gs') {
  setInterval(() => {
    if (!gsSeen) return;   // nothing ever received: no graph full of zeros
    const now = Date.now();
    gsRecent = gsRecent.filter((p) => now - p.at <= GS_LQ_WINDOW_MS);
    let lq = 0;
    if (gsRecent.length) {
      const ts = gsRecent.map((p) => p.ts);
      const sent = Math.round((Math.max(...ts) - Math.min(...ts)) * GS_RATE_HZ) + 1;
      // the window's edges can hide lost packets: also never more than the window could hold
      lq = Math.min(100, Math.round((gsRecent.length / Math.max(sent, 1)) * 100));
    }
    // RSSI / SNR only from a patched Ground Station, and only while its lines keep coming
    const info = gsInfo && now - gsInfo.at <= GS_LQ_WINDOW_MS ? gsInfo : null;
    radio = { time: now, lq, rssi: info ? info.rssi : null, snr: info ? info.snr : null };
    io.emit('radio', radio);
  }, 1000);
}

// one decoded packet from either source; null = this source doesn't report it
function addTelemetry(t) {
  if (TLM_SOURCE === 'cats-gs') {
    // both receivers (Link 1 / Link 2) can print the same packet: count each Ts once
    if (!gsRecent.some((p) => p.ts === t.fcTime)) gsRecent.push({ at: t.time, ts: t.fcTime });
    gsSeen = true;
  }
  t.accel = estimateAccel(t);
  const prev = tlmHistory[tlmHistory.length - 1];
  if (!prev || prev.state !== t.state) event('telemetry', `flight state ${t.stateName}`, t.state >= 3 ? 'warn' : 'info');
  tlmHistory.push(t);
  if (tlmHistory.length > TLM_HISTORY) tlmHistory.shift();
  io.emit('tlm', t);
  const r = radio || {};
  appendCsv(TLM_CSV, [new Date(t.time).toISOString(), t.link, t.stateName, t.fcTime, t.errors, t.lat, t.lon,
    t.altitude, t.velocity, t.accel, t.voltage, t.pyro1, t.pyro2, t.testing, r.lq, r.rssi, r.snr, t.raw]);
}

// ---------- official CATS Ground Station on USB ----------
// It prints (ground_station/src/utils.cpp, Utils::streamUsb), wrapped in terminal colour codes:
//   Link 1: Ts: 12.3, State: 2, Lat: 46.05120, Lon: 14.50610, Alt: 123, Vel: -5, V: 7.9
// The stream has no error flags, pyro continuity or RSSI/SNR: those stay null. Link quality is
// counted from the packets (see GS_RATE_HZ).
// The optional ", LQ: 98, RSSI: -71, SNR: 9" at the end is not in the official firmware: it is printed
// by a Ground Station with our streamUsb patch (link->info.lq() / rssi() / snr()).
const GS_LINE = /Link (\d+): Ts: (-?\d+)\.(-?\d+), State: (\d+), Lat: (-?\d+)\.(-?\d+), Lon: (-?\d+)\.(-?\d+), Alt: (-?\d+), Vel: (-?\d+), V: (-?\d+)\.(-?\d+)(?:, LQ: (\d+), RSSI: (-?\d+), SNR: (-?\d+))?/;

// "%ld.%05ld" of a negative number prints e.g. "-45.-50000" or "0.-50000": rebuild the value from both parts
function fixed(intPart, fracPart, digits) {
  const i = Number(intPart), f = Number(fracPart);
  const negative = intPart.startsWith('-') || fracPart.startsWith('-');
  const value = Math.abs(i) + Math.abs(f) / 10 ** digits;
  return negative ? -value : value;
}

function groundStationLine(raw) {
  const line = raw.replace(/\x1b\[[0-9;]*[A-Za-z]?/g, '').trim();   // drop the colour codes
  if (!line) return;
  const m = line.match(GS_LINE);
  if (!m) {
    if (!/^\*+$|^\**\s*CATS Ground Station\s*\**$/.test(line)) event('CATS GS', line);   // startup banner, warnings
    return;
  }
  if (m[13] !== undefined) gsInfo = { at: Date.now(), lq: Number(m[13]), rssi: Number(m[14]), snr: Number(m[15]) };
  const state = Number(m[4]);
  addTelemetry({
    time: Date.now(),
    link: Number(m[1]),
    state,
    stateName: STATES[state] || '?',
    fcTime: fixed(m[2], m[3], 1),
    errors: null,
    errorNames: null,
    lat: fixed(m[5], m[6], 5),
    lon: fixed(m[7], m[8], 5),
    altitude: Number(m[9]),
    velocity: Number(m[10]),
    voltage: fixed(m[11], m[12], 1),
    pyro1: null,
    pyro2: null,
    testing: null,
    raw: line,
  });
}

// the module went quiet for a long time (restarted?) -> set it up again
setInterval(() => {
  const now = Date.now();
  if (RECEIVER.port && radioSetupAt && now - Math.max(radioLastFrame, radioSetupAt) > RADIO_SILENT_MS) {
    event('radio', `nothing from the telemetry module for ${RADIO_SILENT_MS / 1000} s`, 'warn');
    setupRadio('silent');
  }
}, 1000);

// ---------- ESP-NOW station #1 ----------
function stationLine(raw) {
  const f = raw.trim().split(',');
  switch (f[0]) {
    case 'ST':
      return onStatus(f);
    case 'RSSI':
      return onRssi(f);
    case 'TEMP': {
      const num = (s) => (s === undefined || s === '' ? null : Number(s));
      temp = { ...temp, time: Date.now(), station: num(f[1]), rocket: num(f[2]) };
      return io.emit('temp', temp);
    }
    case 'LOCAL':   // LOCAL,<id>,<cmd>,<arg>,<reason>   (a switch on #1 sent a command)
      return event('#1', `${f.slice(4).join(',')} -> ${f[2]} ${f[2] === 'ARM' || f[2] === 'DISARM' ? pcbList(+f[3]) : f[3] === '1' ? 'ON' : 'OFF'}`);
    case 'ACK': {   // ACK,<id>,<cmd>,<arg>,<result>,<tries>,<ms>,<armed mask>
      const [, , cmd, arg, result, tries, ms] = f;
      const what = cmd === 'ARM' || cmd === 'DISARM' ? `${cmd} ${pcbList(+arg)}` : `${cmd} ${arg === '1' ? 'ON' : 'OFF'}`;
      return event('rocket', `${what}: ${result}` + (Number(tries) ? ` (${tries} tries, ${ms} ms)` : ''),
        result === 'OK' ? 'ok' : 'bad');
    }
    case 'READY':
      return event('#1', `ready, MAC ${f[1]}`);
    case 'LOG':
      return event('#1', f.slice(1).join(','));
  }
}

// ST,<link>,<armed>,<feedback>,<enabled>,<quiet>,<cameras>,<enable sw>,<silent sw>,<camera sw>,
//    <arm sw mask>,<disarm sw mask>,<led mask>          (led mask: see gs_node1_station)
function onStatus(f) {
  const num = (s) => (s === undefined || s === '-1' ? null : Number(s));
  const bool = (s) => (s === undefined || s === '-1' ? null : s === '1');
  const next = {
    time: Date.now(),
    link: f[1] === '1',
    armed: num(f[2]),
    feedback: num(f[3]),
    enabled: bool(f[4]),
    quiet: f[5] === '1',
    cameras: bool(f[6]),
    enableSwitch: bool(f[7]),
    silentSwitch: bool(f[8]),
    cameraSwitch: bool(f[9]),
    armSwitches: num(f[10]),
    disarmSwitches: num(f[11]),
    leds: num(f[12]),
  };
  const was = status;
  if (was.time) {
    if (next.quiet !== was.quiet) event('esp-now', next.quiet ? 'QUIET MODE - ESP-NOW radio silent' : 'ESP-NOW transmitting again', 'warn');
    else if (next.link !== was.link && !next.quiet) event('esp-now', `rocket link ${next.link ? 'UP' : 'DOWN'}`, next.link ? 'ok' : 'bad');
    if (next.enableSwitch !== was.enableSwitch && next.enableSwitch !== null) event('switch', `ENABLE switch ${next.enableSwitch ? 'ON' : 'OFF'}`);
    if (next.cameraSwitch !== was.cameraSwitch && next.cameraSwitch !== null) event('switch', `CAMERA switch ${next.cameraSwitch ? 'ON' : 'OFF'}`);
    if (next.cameras !== was.cameras && next.cameras !== null) event('rocket', next.cameras ? 'cameras RECORDING (PCB 1 powered)' : 'cameras off (PCB 1 safe)', next.cameras ? 'ok' : 'info');
    if (next.enabled !== was.enabled && next.enabled !== null) event('rocket', next.enabled ? 'ENABLED - arming possible' : 'DISABLED', next.enabled ? 'warn' : 'ok');
    if (next.armed !== null && was.armed !== null && next.armed !== was.armed) {
      for (let i = 0; i < NUM_PCBS; i++) {
        const on = (next.armed >> i) & 1;
        if (on !== ((was.armed >> i) & 1)) event('rocket', `PCB ${i + 1} ${on ? 'ARMED' : 'SAFE'}`, on ? 'bad' : 'ok');
      }
    }
  }
  status = next;
  io.emit('status', status);
}

function onRssi(f) {
  const packets = Number(f[4]);
  const msg = {
    time: Date.now(),
    value: packets ? Number(f[1]) : null,   // null = no packet in these 100 ms
    min: packets ? Number(f[2]) : null,
    max: packets ? Number(f[3]) : null,
    packets,
    quiet: status.quiet,
  };
  rssiHistory.push(msg);
  if (rssiHistory.length > RSSI_HISTORY) rssiHistory.shift();
  io.emit('rssi', msg);
  const s = status;
  const bit = (i) => (s.armed === null ? null : ((s.armed >> i) & 1) === 1);
  appendCsv(ESPNOW_CSV, [new Date(msg.time).toISOString(), msg.value, msg.min, msg.max, packets, s.link, s.quiet,
    s.enabled, s.armed, bit(0), bit(1), bit(2), s.feedback, s.cameras, s.enableSwitch, s.silentSwitch, s.cameraSwitch,
    s.armSwitches, s.disarmSwitches, s.leds, temp.station, temp.rocket, temp.pi]);
}

// ---------- serial ports (as in monitor_server.js) ----------
function write(board, text) {
  if (board.port && board.port.isOpen) board.port.write(text + '\n');
}

function openBoard(board) {
  const sp = new SerialPort({ path: board.path, baudRate: BAUD, autoOpen: false });
  if (board.binary) {
    sp.on('data', (chunk) => {
      sp.lastData = Date.now();
      board.onData(chunk);
    });
  } else {
    sp.pipe(new ReadlineParser({ delimiter: '\n' })).on('data', (line) => {
      sp.lastData = Date.now();
      board.onLine(line);
    });
  }
  sp.on('open', () => {
    // USB boards: see nativeUsb above. The radio module's UART has no such lines to set.
    // On Linux the library also clears "break", which some USB serial devices (the CATS Ground
    // Station) don't support: "Operation not supported, cannot set". Not a port failure - Linux
    // already turns DTR/RTS on when the port opens - so it is noted once, not treated as an error.
    if (!board.binary) {
      sp.set({ dtr: board.nativeUsb, rts: board.nativeUsb }, (err) => {
        if (err && !board.setWarned) {
          board.setWarned = true;
          event(board.name, `could not set DTR/RTS (${err.message}) - fine on Linux, continuing`);
        }
      });
    }
    sp.lastData = Date.now();
    board.port = sp;
    ports[board === RECEIVER ? 'receiver' : 'station'] = true;
    io.emit('ports', ports);
    event(board.name, `connected on ${board.path}`, 'ok');
    board.onOpen();
  });
  sp.on('close', () => reopenBoard(board, sp, 'disconnected'));
  sp.on('error', (err) => reopenBoard(board, sp, err.message));
  sp.open((err) => {
    if (err) {
      if (board.lastError !== err.message) console.log(`${board.name} not available on ${board.path} (${err.message})`);
      board.lastError = err.message;
      setTimeout(() => openBoard(board), RETRY_MS);
    }
  });
}

// A board that resets on its own USB port (ESP32-S2) re-enumerates, and the old handle can
// stay open without an error, so a silent port is closed and reopened too.
function reopenBoard(board, sp, reason) {
  if (sp.dead) return;
  sp.dead = true;
  if (board.port === sp) board.port = null;
  ports[board === RECEIVER ? 'receiver' : 'station'] = false;
  io.emit('ports', ports);
  event(board.name, `${reason}, reopening ${board.path}`, 'bad');
  if (board === STATION) {
    status = { ...status, time: Date.now(), link: false, armed: null, feedback: null, enabled: null };
    io.emit('status', status);
  }
  sp.removeAllListeners('close');
  if (sp.isOpen) sp.close(() => {});
  setTimeout(() => openBoard(board), RETRY_MS);
}

openBoard(RECEIVER);
openBoard(STATION);

setInterval(() => write(STATION, 'HB'), HB_MS);
setInterval(() => write(STATION, 'STREAM,1'), ASK_MS);
setInterval(() => {
  const sp = STATION.port;
  if (sp && Date.now() - sp.lastData > STATION.silentMs) reopenBoard(STATION, sp, 'silent for 3 s');
}, 500);

// ---------- Raspberry Pi temperature (Linux only) ----------
const PI_TEMP_FILE = process.env.PI_TEMP_FILE || '/sys/class/thermal/thermal_zone0/temp';   // env: for testing
const PI_TEMP_MS = 2000;
if (fs.existsSync(PI_TEMP_FILE)) {
  setInterval(() => {
    fs.readFile(PI_TEMP_FILE, 'utf8', (err, data) => {
      if (err) return;
      const pi = Math.round(Number(data) / 100) / 10;   // millidegrees -> °C, one decimal
      if (pi >= 80 && (temp.pi === null || temp.pi < 80)) event('pi', `Raspberry Pi is hot: ${pi} °C (throttles at 85 °C)`, 'warn');
      temp = { ...temp, time: Date.now(), pi };
      io.emit('temp', temp);
    });
  }, PI_TEMP_MS);
}

// ---------- browsers ----------
io.on('connection', (socket) => {
  socket.emit('snapshot', {
    now: Date.now(), history: tlmHistory, radio, gnss, version, status, temp, rssi: rssiHistory, events, ports,
  });

  // display only: nothing from the browsers is listened to
});

// stop the stream on Ctrl+C / kill so #1 doesn't keep sending to the next program
for (const sig of ['SIGINT', 'SIGTERM']) {
  process.on(sig, () => {
    write(STATION, 'STREAM,0');
    setTimeout(() => process.exit(0), 100);
  });
}
