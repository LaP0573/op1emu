#!/usr/bin/env node
// usbmidi_probe.mjs: zprobe's probe (scripts/zprobe/probe_cli.mjs) in the EMULATED unit, over op1emu's USB MIDI socket
// (--usb-midi-socket PATH): the same wire (program changes in, SysEx F0 7D 50 52 out; probe_wire.h), no MIDI port.
// It needs zprobe and markers on the emulator's disk, as on the unit.
//
//   node tools/usbmidi_probe.mjs SOCKET hello            the probe's state
//   node tools/usbmidi_probe.mjs SOCKET log [n]          the newest n lines of the unit's log
//   node tools/usbmidi_probe.mjs SOCKET shot OUT.png     a screen shot
// PROBE_CH=n: the channel (default 4, the owner's unit's MIDI channel, as scripts/probe.sh).
import { writeFileSync } from "node:fs";
import { deflateSync } from "node:zlib";
import net from "node:net";

const HELLO = 1, SHOT = 2, READ_SHOT = 3, READ_LOG = 4, LOG_ON = 5;
const HEAD = { [HELLO]: 32, [SHOT]: 4, [READ_SHOT]: 8, [READ_LOG]: 8, [LOG_ON]: 4 };
const CHUNK = 4096, FRAME = 480 * 256 * 2, TIMEOUT_MS = 1500, TRIES = 6;
const CH = Number(process.env.PROBE_CH || 4) - 1;

function unpack(src) {
  const out = [];
  for (let at = 0; at < src.length; ) {
    const tops = src[at++], g = Math.min(7, src.length - at);
    for (let i = 0; i < g; i++, at++) out.push(src[at] | (((tops >> i) & 1) << 7));
  }
  return Uint8Array.from(out);
}
const u32 = (v) => [v & 255, (v >>> 8) & 255, (v >>> 16) & 255, (v >>> 24) & 255];
const ld32 = (a, i = 0) => (a[i] | (a[i + 1] << 8) | (a[i + 2] << 16) | (a[i + 3] << 24)) >>> 0;
function pcs(cmd, seq, args = []) {
  const b = [0x50, 0x52, cmd, seq & 0x7f, ...args];
  b.push((256 - (b.reduce((a, x) => a + x, 0) & 255)) & 255);
  return [127, ...b.flatMap((x) => [32 + (x >> 4), 32 + (x & 15)]), 126];
}
function decode(m) {
  if (m.length < 8 || m[0] !== 0xf0 || m[1] !== 0x7d || m[2] !== 0x50 || m[3] !== 0x52 || m[m.length - 1] !== 0xf7) return null;
  const cmd = m[4] & 0x3f, status = m[6], hl = status === 0 || cmd === READ_SHOT ? HEAD[cmd] || 0 : 0;
  const hp = hl + Math.ceil(hl / 7), inner = m.slice(7, m.length - 1);
  const head = hp <= inner.length ? unpack(inner.slice(0, hp)) : new Uint8Array(0);
  return { cmd, seq: m[5], status, head, body: unpack(inner.slice(Math.min(hp, inner.length))) };
}
const CRC = Array.from({ length: 256 }, (_, n) => { let c = n; for (let k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1; return c >>> 0; });
const crc32 = (b) => { let c = 0xffffffff; for (const x of b) c = CRC[(c ^ x) & 255] ^ (c >>> 8); return (c ^ 0xffffffff) >>> 0; };
function chunk(type, data) {
  const t = Buffer.from(type), len = Buffer.alloc(4), crc = Buffer.alloc(4);
  len.writeUInt32BE(data.length); crc.writeUInt32BE(crc32(Buffer.concat([t, data])));
  return Buffer.concat([len, t, data, crc]);
}
function png(frame, rows = 216) {
  const W = 480, raw = Buffer.alloc(rows * (1 + W * 3));
  for (let y = 0, o = 0; y < rows; y++) {
    raw[o++] = 0;
    for (let x = 0; x < W; x++) {
      const i = (y + ((479 - x) << 8)) * 2, v = frame[i] | (frame[i + 1] << 8);
      raw[o++] = (((v >> 11) & 31) * 255 / 31) | 0; raw[o++] = (((v >> 5) & 63) * 255 / 63) | 0; raw[o++] = ((v & 31) * 255 / 31) | 0;
    }
  }
  const ihdr = Buffer.alloc(13);
  ihdr.writeUInt32BE(W, 0); ihdr.writeUInt32BE(rows, 4); ihdr[8] = 8; ihdr[9] = 2;
  return Buffer.concat([Buffer.from([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]), chunk("IHDR", ihdr), chunk("IDAT", deflateSync(raw)), chunk("IEND", Buffer.alloc(0))]);
}

const [path, cmd, a1] = process.argv.slice(2);
if (!path || !cmd) { console.log("usage: node usbmidi_probe.mjs SOCKET hello | log [n] | shot OUT.png"); process.exit(2); }
const sock = await new Promise((ok, no) => { const s = /^tcp:\d+$/.test(path) ? net.connect(Number(path.slice(4)), "127.0.0.1") : net.createConnection({ path }); s.once("connect", () => ok(s)); s.once("error", no); });
const waiting = new Map();
let sysex = null;
sock.on("data", (buf) => {
  for (const x of buf) {
    if (x === 0xf0) { sysex = [x]; continue; }
    if (!sysex) continue;
    if (x >= 0xf8) continue;
    sysex.push(x);
    if (x === 0xf7) {
      const a = decode(sysex);
      sysex = null;
      if (a) { const r = waiting.get(a.cmd + "/" + a.seq); if (r) { waiting.delete(a.cmd + "/" + a.seq); r(a); } }
    } else if (x >= 0x80) sysex = null;
  }
});
let seq = 0;
async function ask(c, args = []) {
  for (let t = 0; t < TRIES; t++) {
    const s = seq = (seq % 0x3f) + 1, k = c + "/" + s;
    const got = new Promise((res) => { waiting.set(k, res); setTimeout(() => { if (waiting.delete(k)) res(null); }, TIMEOUT_MS); });
    const bytes = [];
    for (const v of pcs(c, s, args)) bytes.push(0xc0 | CH, v);
    sock.write(Buffer.from(bytes));
    const a = await got;
    if (a) return a;
  }
  throw new Error("no answer to command " + c + " after " + TRIES + " tries (zprobe and markers on the emulator's disk? the unit's MIDI channel " + (CH + 1) + "?)");
}
const hello = (a) => { const h = a.head; return { version: ld32(h), sink: ld32(h, 4), shot: ld32(h, 8), shotBytes: ld32(h, 12), live: ld32(h, 16) & 1, logHead: ld32(h, 20), ring: ld32(h, 24), frames: ld32(h, 28) }; };
try {
  if (cmd === "hello") console.log(hello(await ask(HELLO)));
  else if (cmd === "log") {
    let h = hello(await ask(HELLO));
    if (h.sink === 0) { await ask(LOG_ON); for (let t = 0; t < 50 && h.sink === 0; t++) { await new Promise((r) => setTimeout(r, 50)); h = hello(await ask(HELLO)); } }
    let from = Math.max(0, h.logHead - h.ring), bytes = [];
    for (;;) {
      const a = await ask(READ_LOG, [...u32(from), ...u32(CHUNK)]), head = ld32(a.head), start = ld32(a.head, 4);
      if (start !== from) bytes = [];
      bytes.push(...a.body);
      from = start + a.body.length;
      if (from >= head || !a.body.length) break;
    }
    const lines = Buffer.from(bytes).toString("latin1").split("\n");
    lines.pop();
    for (const l of lines.slice(-(Number(a1) || 50))) console.log(l);
  } else if (cmd === "shot") {
    const before = hello(await ask(HELLO));
    await ask(SHOT);
    let now = before;
    for (let t = 0; now.shot === before.shot; t++) { if (t > 100) throw new Error("no shot taken"); await new Promise((r) => setTimeout(r, 50)); now = hello(await ask(HELLO)); }
    const frame = new Uint8Array(FRAME), t1 = Date.now();
    for (let off = 0; off < FRAME; off += CHUNK) {
      const a = await ask(READ_SHOT, [...u32(off), ...u32(CHUNK)]);
      if (a.status) throw new Error("read shot: status " + a.status);
      frame.set(a.body, ld32(a.head, 4));
    }
    writeFileSync(a1 || "shot.png", png(frame));
    console.log((a1 || "shot.png") + ": 480 x 216, transfer " + (Date.now() - t1) + " ms");
  } else throw new Error("what is " + cmd + "?");
} catch (e) { console.error("FAILED: " + e.message); process.exitCode = 1; }
sock.destroy();
