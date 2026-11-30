// page_test.mjs: open the live view in headless Chrome, play it with the mouse as the owner would, keep screenshots.
//
//   node tools/page_test.mjs [http://localhost:8020/] [out folder]
//
// Restarts the session (the page's restart button), latches shift with a right-click, clicks the metronome key
// (meter's page must open: the screen changes and the page sends 38 down, 1 down, 1 up, 38 up: a latch is for one
// action and lets go by itself), turns the blue knob with the mouse wheel, latches shift again and closes the page,
// and keeps a screenshot of the whole page after each step.
import { spawn } from 'node:child_process';
import fs from 'node:fs';

const url = process.argv[2] || 'http://localhost:8020/';
const out = process.argv[3] || 'results/live-view';
const width = +(process.env.WIDTH || 1600), height = +(process.env.HEIGHT || 860);
fs.mkdirSync(out, { recursive: true });
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const chrome = '/Applications/Google Chrome.app/Contents/MacOS/Google Chrome';
const port = 9300 + Math.floor(Math.random() * 500);
const prof = fs.mkdtempSync('/tmp/op1-page-test-');
const proc = spawn(chrome, ['--headless=new', `--remote-debugging-port=${port}`, `--user-data-dir=${prof}`,
  `--window-size=${width},${height}`, '--hide-scrollbars', '--autoplay-policy=no-user-gesture-required', 'about:blank'],
  { stdio: 'ignore' });
let failures = 0;
const check = (name, ok, detail = '') => { console.log(ok ? 'PASS' : 'FAIL', name, detail); if (!ok) failures++; };

let targets;
for (let i = 0; i < 50; i++) {
  try { targets = await (await fetch(`http://127.0.0.1:${port}/json/list`)).json(); if (targets.length) break; } catch {}
  await sleep(200);
}
const page = targets.find((t) => t.type === 'page');
const ws = new WebSocket(page.webSocketDebuggerUrl);
await new Promise((r) => { ws.onopen = r; });
let id = 0; const waiting = new Map();
ws.onmessage = (e) => { const m = JSON.parse(e.data); if (m.id && waiting.has(m.id)) { waiting.get(m.id)(m); waiting.delete(m.id); } };
const cdp = (method, params = {}) => new Promise((r) => { const i = ++id; waiting.set(i, r); ws.send(JSON.stringify({ id: i, method, params })); });
const js = async (expr) => (await cdp('Runtime.evaluate', { expression: expr, awaitPromise: true, returnByValue: true })).result?.result?.value;
async function shot(name) {
  const r = await cdp('Page.captureScreenshot', { format: 'png' });
  fs.writeFileSync(`${out}/${name}.png`, Buffer.from(r.result.data, 'base64'));
}
async function centre(sel) {
  return js(`(() => { const r = document.querySelector(${JSON.stringify(sel)}).getBoundingClientRect(); return [r.x + r.width / 2, r.y + r.height / 2]; })()`);
}
async function click(sel, button = 'left', hold = 120) {
  const [x, y] = await centre(sel);
  await cdp('Input.dispatchMouseEvent', { type: 'mouseMoved', x, y });
  await cdp('Input.dispatchMouseEvent', { type: 'mousePressed', x, y, button, buttons: button === 'left' ? 1 : 2, clickCount: 1 });
  await sleep(hold);
  await cdp('Input.dispatchMouseEvent', { type: 'mouseReleased', x, y, button, buttons: 0, clickCount: 1 });
}
const screenHash = () => js(`(() => { const c = document.getElementById('screen'); const d = c.getContext('2d').getImageData(0, 0, 480, 216).data; let h = 2166136261; for (let i = 0; i < d.length; i += 4) h = Math.imul(h ^ (d[i] | d[i+1] << 8 | d[i+2] << 16), 16777619); return h >>> 0; })()`);
const state = () => js(`document.getElementById('st-state').textContent`);
async function waitScreenChange(h0, ms = 15000) { const t0 = Date.now(); while (Date.now() - t0 < ms) { const h = await screenHash(); if (h !== h0) return h; await sleep(150); } return h0; }

await cdp('Page.enable');
await cdp('Runtime.enable');
await cdp('Emulation.setDeviceMetricsOverride', { width, height, deviceScaleFactor: 1, mobile: false });
await cdp('Page.navigate', { url });
for (let i = 0; i < 100 && (await state()) !== 'running'; i++) await sleep(200);
await sleep(1500);
await click('#btn-reset');
await sleep(500);
for (let i = 0; i < 200 && (await state()) !== 'running'; i++) await sleep(200);
await sleep(2500);
check('the page shows a running unit', (await state()) === 'running');
await shot('page-live-1-booted');

const sentBefore = await js('window.op1.sent.length');
let h = await screenHash();
await click('.key[data-name="shift"]', 'right');        // latch shift
await sleep(300);
await click('.key[data-name="metronome"]');
const hMeter = await waitScreenChange(h);
await sleep(1500);
const sent = await js(`window.op1.sent.slice(${sentBefore}).map((m) => JSON.stringify(m))`);
check('shift latched + metronome click sends 38 down, 1 down, 1 up', JSON.stringify(sent).includes('\\"key\\":38') &&
      JSON.stringify(sent).includes('\\"key\\":1,\\"down\\":true') && JSON.stringify(sent).includes('\\"key\\":1,\\"down\\":false'), sent.join(' '));
check("meter's page appears (the screen changed)", hMeter !== h);
check('the latch let go after the click', !(await js(`document.querySelector('.key[data-name="shift"]').classList.contains('down')`)));
await shot('page-live-2-meter-page');

h = await screenHash();
const [kx, ky] = await centre('.knob[data-knob="0"]');
for (let i = 0; i < 3; i++) { await cdp('Input.dispatchMouseEvent', { type: 'mouseWheel', x: kx, y: ky, deltaX: 0, deltaY: -100 }); await sleep(250); }
const hTurn = await waitScreenChange(h);
await sleep(1200);
check('the blue knob turned by the wheel changes the page', hTurn !== h);
await shot('page-live-3-meter-blue-knob');

h = await screenHash();
await click('.key[data-name="shift"]', 'right');         // latch shift again: it lets go after the click
await sleep(300);
await click('.key[data-name="metronome"]');
await sleep(300);
check('the latch let go again', !(await js(`document.querySelector('.key[data-name="shift"]').classList.contains('down')`)));
const hBack = await waitScreenChange(h);
await sleep(1500);
check("shift + metronome again closes meter's page", hBack !== h);
await shot('page-live-4-tape-again');

await click('#btn-help');
await sleep(600);
await shot('page-live-5-help');
await js(`document.getElementById('btn-close').click()`);
console.log(`${failures} failure(s); screenshots in ${out}`);
ws.close();
proc.kill();
process.exit(failures ? 1 : 0);
