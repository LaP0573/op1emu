// live_test.mjs: drive the live view over its WebSocket as a viewer would, check what the unit does, keep the frames.
//
//   node tools/live_test.mjs [ws://localhost:8020/ws] [out folder] [restarts]
//
// From the session being shown (restart first with --fresh): mixer, tape, play (the time must run), stop, synth,
// drum, mixer, keyboard notes on the synth; then N restarts, each followed by a key that must change the screen.
// Every frame is kept as a PNG (frames/NNNNN.png) for a GIF; checks print PASS or FAIL; exit 1 on any FAIL.
import zlib from 'node:zlib';
import fs from 'node:fs';

const url = process.argv[2] || 'ws://localhost:8020/ws';
const out = process.argv[3] || 'out/live-test';
const restarts = +(process.argv[4] || 5);
const fresh = process.argv.includes('--fresh');
fs.mkdirSync(`${out}/frames`, { recursive: true });

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
let frame = null, frameMs = 0, frames = 0, status = {}, kept = 0, failures = 0;
const log = (...a) => console.log(new Date().toISOString().slice(11, 19), ...a);

function png(rgb565) {
  const w = 480, h = 216, raw = Buffer.alloc((w * 3 + 1) * h);
  for (let y = 0; y < h; y++) for (let x = 0; x < w; x++) {
    const v = rgb565.readUInt16LE((y * w + x) * 2), o = y * (w * 3 + 1) + 1 + x * 3;
    const r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
    raw[o] = (r << 3) | (r >> 2); raw[o + 1] = (g << 2) | (g >> 4); raw[o + 2] = (b << 3) | (b >> 2);
  }
  const chunk = (t, d) => { const l = Buffer.alloc(4); l.writeUInt32BE(d.length); const td = Buffer.concat([Buffer.from(t), d]);
    const c = Buffer.alloc(4); c.writeUInt32BE(zlib.crc32(td) >>> 0); return Buffer.concat([l, td, c]); };
  const ih = Buffer.alloc(13); ih.writeUInt32BE(w); ih.writeUInt32BE(h, 4); ih[8] = 8; ih[9] = 2;
  return Buffer.concat([Buffer.from([137, 80, 78, 71, 13, 10, 26, 10]), chunk('IHDR', ih), chunk('IDAT', zlib.deflateSync(raw)), chunk('IEND', Buffer.alloc(0))]);
}

const ws = new WebSocket(url);
ws.binaryType = 'arraybuffer';
ws.onmessage = (e) => {
  if (typeof e.data === 'string') { const m = JSON.parse(e.data); if (m.t === 'status') status = m; return; }
  const b = Buffer.from(e.data);
  if (b[0] !== 1) return;                // 2: a block of sound
  frameMs = b.readUInt32LE(1);
  frame = zlib.inflateSync(b.subarray(5));
  frames++;
  fs.writeFileSync(`${out}/frames/${String(kept++).padStart(5, '0')}.png`, png(frame));
};
await new Promise((r) => { ws.onopen = r; });

const send = (m) => ws.send(JSON.stringify(m));
async function press(key, hold = 100) { send({ t: 'key', key, down: true }); await sleep(hold); send({ t: 'key', key, down: false }); }
function shot(name) { if (frame) fs.writeFileSync(`${out}/${name}.png`, png(frame)); return frame ? Buffer.from(frame) : null; }
function check(name, ok, detail = '') { log(ok ? 'PASS' : 'FAIL', name, detail); if (!ok) failures++; }
const differs = (a, b) => a && b && !a.equals(b);
async function waitRunning(notSession, limit = 120000) {
  const t0 = Date.now();
  while (Date.now() - t0 < limit) {
    if (status.state === 'running' && status.session && status.session !== notSession && frame) return true;
    await sleep(100);
  }
  return false;
}
// a step: press, wait until the screen changes (up to `limit` ms of wall time), keep a shot
async function step(name, key, limit = 6000) {
  const before = shot(`${name}-before`);
  const f0 = frames;
  await press(key);
  const t0 = Date.now();
  while (Date.now() - t0 < limit && !(frames > f0 && differs(frame, before))) await sleep(50);
  await sleep(700);                    // let the screen settle
  const after = shot(name);
  log(`${name}: key ${key}, unit ${(status.unit_ms / 1000).toFixed(2)} s, speed ${status.speed}, last "${status.last}", key queue ${status.kq}, stuck ${status.stuck_ms} ms`);
  return { before, after };
}

if (fresh) { send({ t: 'reset' }); await sleep(300); }
check('a running session', await waitRunning(0), `session ${status.session}`);
await sleep(1500);
shot('00-booted');

const s1 = await step('01-mixer', 5); check('mixer changes the screen', differs(s1.before, s1.after));
const s2 = await step('02-tape', 4); check('tape changes the screen', differs(s2.before, s2.after));
const u0 = status.unit_ms;
const s3 = await step('03-play', 34); check('play changes the screen', differs(s3.before, s3.after));
const p1 = shot('03-play-a'); await sleep(2000); const p2 = shot('03-play-b');
check('the tape runs while playing (the screen moves on its own)', differs(p1, p2), `unit ${u0} -> ${status.unit_ms} ms`);
async function loudest(ms) { let most = -120; const t0 = Date.now(); while (Date.now() - t0 < ms) { most = Math.max(most, +status.tx_peak_db || -120); await sleep(100); } return most; }
const tapeLevel = await loudest(2500);
check('the playing tape sounds (the unit sends sound out)', tapeLevel > -50, `loudest ${tapeLevel} dBFS`);
const m0 = await step('03-mixer-playing', 5);
const ma = shot('03-mixer-a'); await sleep(600); const mb = shot('03-mixer-b');
const meters = (a, b) => { if (!a || !b) return false; for (let y = 0; y < 100; y++) for (let x = 0; x < 480; x++) { const i = (y * 480 + x) * 2; if (a.readUInt16LE(i) !== b.readUInt16LE(i)) return true; } return false; };
check('the meters of the mixer move while the tape plays', meters(ma, mb));
await step('03-tape-again', 4);
const s4 = await step('04-stop', 35); check('stop changes the screen', differs(s4.before, s4.after));
await sleep(3000);                     // the tape coasts to a stop, as the unit's does
const q1 = shot('04-stop-a'); await sleep(1500); const q2 = shot('04-stop-b');
check('the tape stands still once stopped', !differs(q1, q2));
const s5 = await step('05-synth', 2); check('synth changes the screen', differs(s5.before, s5.after));
const s6 = await step('06-drum', 3); check('drum changes the screen', differs(s6.before, s6.after));
const s7 = await step('07-mixer', 5); check('mixer again changes the screen', differs(s7.before, s7.after));
await step('08-synth', 2);
for (const k of [39, 40, 41, 42, 28, 13, 14]) { await press(k, 250); await sleep(250); }
shot('09-notes');
send({ t: 'key', key: 39, down: true });
const noteLevel = await loudest(2000);
send({ t: 'key', key: 39, down: false });
check('a held synth note sounds', noteLevel > -50, `loudest ${noteLevel} dBFS`);
check('the key thread took every key', status.kq === 0 && status.pending === 0 && status.stuck_ms < 1000,
      `queue ${status.kq}, pending ${status.pending}, stuck ${status.stuck_ms} ms`);

for (let i = 1; i <= restarts; i++) {
  const old = status.session;
  send({ t: 'reset' });
  const ok = await waitRunning(old, 30000);
  check(`restart ${i}: a new session`, ok, `${old} -> ${status.session}`);
  await sleep(1000);
  const s = await step(`10-restart-${i}-metronome`, 1);
  check(`restart ${i}: the metronome key opens the tempo screen`, differs(s.before, s.after));
  await press(4);
  await sleep(800);
}
log(`${failures} failure(s); ${kept} frames kept in ${out}/frames`);
ws.close();
process.exit(failures ? 1 : 0);
