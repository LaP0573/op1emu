"""live_server.py: the live view of the emulator, served at http://127.0.0.1:8020/ (Python's standard library only).

    cd . && python3 -I tools/live_server.py [--port 8020] [--fork-ms 6000] [--ldr FILE] [--disk DIR]

It starts ./op1emu in live mode (src/live.c) on a fresh copy of disk/ (an APFS clone in out/live/disk), shows the
boot's frames while the image boots, and keeps the booted emulator (the "zygote") to fork a fresh session from on
every restart. On a host with no fork (Windows) every session is an emulator of its own, on its own copy of the disk
(out/live/s-N/), and one more is kept booted and waiting (SpareEmulator below): a restart shows that spare at once.
--ldr and --disk name the firmware image and the disk folder when they are not where this checkout expects them.
The page (web/index.html) gets the frames and the status over a WebSocket at ws (relative to the
page), and sends keys and knob turns back:
  server -> page  binary: 0x01, the unit's ms (u32 LE), zlib(480 x 216 RGB565 LE, row-major)
                  text:   {"t":"status", ...} and {"t":"log","line":...}
  page -> server  text:   {"t":"key","key":N,"down":true|false}, {"t":"turn","knob":K,"steps":S}, {"t":"reset"}
Every viewer sees the same session.
"""
import argparse, asyncio, base64, collections, hashlib, json, mimetypes, os, shutil, signal, socket, struct, subprocess, sys, time, zlib

EMU = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WEB = os.path.join(EMU, 'web')
LIVE = os.path.join(EMU, 'out', 'live')
LDR = os.path.join(os.path.dirname(EMU), 'unit', 'install-folder', 'open-field-os.ldr')
BIN = os.path.join(EMU, 'op1emu')   # set in main (--bin)
DISK = os.path.join(EMU, 'disk')    # set in main (--disk)
GUID = b'258EAFA5-E914-47DA-95CA-C5AB0DC85B11'
PREFIXES = ('/op1',)


def log(*a):
    print(time.strftime('%H:%M:%S'), *a, flush=True)


def short(path):
    """A path as the messages give it: from the emulator's folder (out/live/stderr.txt) when it lies there."""
    try:
        rel = os.path.relpath(path, EMU)
    except ValueError:          # another drive
        return path
    return path if rel.startswith('..') else rel.replace(os.sep, '/')


class Emulator:
    """The emulator process (the zygote) and the connection of the session being shown."""

    def __init__(self, fork_ms, hub):
        self.fork_ms = fork_ms
        self.hub = hub
        self.proc = None
        self.writer = None
        self.reader_task = None
        self.state = 'starting'
        self.status = {}
        self.booted = False
        self.frame_times = collections.deque(maxlen=120)
        self.generation = 0
        self.lock = asyncio.Lock()
        self.last_reset = 0.0
        self.last_sent = ''
        self.addr = os.path.join(LIVE, 'ctl.sock')     # the emulator's socket: a path, or tcp:PORT (127.0.0.1)
        self.stderr_path = os.path.join(LIVE, 'stderr.txt')

    def command(self, binary, disk, out, addr, spare=False):
        """The emulator's command line (spare: it boots without waiting for this server, src/live.c)."""
        cmd = [binary, '--syms', os.path.join(EMU, 'syms.txt'), '--disk', disk, '--out', out,
               '--live', addr, '--live-fork-ms', str(self.fork_ms), '--live-frames', getattr(self, 'frames', 'auto')]
        if spare:
            cmd.append('--live-spare')
        if getattr(self, 'rom', None):
            cmd += ['--rom', self.rom]
        if getattr(self, 'timing', None):     # realistic timing (src/timing.c), only when asked
            cmd += ['--timing', self.timing]
        cmd += ['--rtc', 'host']      # the unit's clock reads the Mac's local time, as the unit's keeps its owner's
        # the USB MIDI link (src/usbmidi.c), only when asked: every session makes its own socket (out/live/usbmidi-PID.sock;
        # out/live/usbmidi.sock points at the running session's), or a CoreMIDI port of that name (never "op-1")
        if getattr(self, 'usb_midi', False):
            cmd += ['--usb-midi-socket', os.path.join(LIVE, 'usbmidi-%p.sock')]
        if getattr(self, 'usb_midi_port', None):
            cmd += ['--usb-midi-port', self.usb_midi_port]
        cmd.append(LDR)
        return cmd

    @staticmethod
    def spawn(cmd, out):
        """Run the emulator with its output in files of the folder out."""
        if os.name == 'nt':      # no session to start there: no console window, and no share in the server's Ctrl-C
            extra = dict(creationflags=subprocess.CREATE_NO_WINDOW, stdin=subprocess.DEVNULL)
        else:
            extra = dict(start_new_session=True)
        return subprocess.Popen(cmd, cwd=EMU, stdout=open(os.path.join(out, 'stdout.txt'), 'w'),
                                stderr=open(os.path.join(out, 'stderr.txt'), 'w'), **extra)

    def session_dir(self):
        return os.path.join(LIVE, 's-%s' % self.status.get('session', 0))

    def start(self):
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        if os.path.exists(LIVE):
            shutil.rmtree(LIVE, ignore_errors=True)
        os.makedirs(LIVE)
        # the emulator runs from its own copy, so a rebuild of ./op1emu never touches a running view
        binary = os.path.join(LIVE, os.path.basename(BIN))
        shutil.copy2(BIN, binary)
        disk = os.path.join(LIVE, 'disk')
        # macOS: an APFS clone (cp -c). Elsewhere GNU cp: a reflink where the file system has them, and a sparse
        # file's holes kept (a .emmc.img that holds tapes), which shutil.copytree would write out at full length
        quick = ['cp', '-c', '-R'] if sys.platform == 'darwin' else ['cp', '-a', '--reflink=auto', '--sparse=always']
        if subprocess.run(quick + [DISK, disk]).returncode:
            shutil.rmtree(disk, ignore_errors=True)
            shutil.copytree(DISK, disk)
        cmd = self.command(binary, disk, LIVE, self.addr)
        log('starting', ' '.join(cmd))
        self.proc = self.spawn(cmd, LIVE)
        self.booted = False
        self.state = 'booting'
        self.status = {}
        self.generation += 1
        asyncio.get_event_loop().create_task(self.connect(self.generation))

    @staticmethod
    async def open_addr(addr):
        """One try at an emulator's socket: (reader, writer), or None when nothing listens there yet."""
        try:
            if addr.startswith('tcp:'):
                # on Windows a connection nobody takes fails only after 2 s: a quarter of a second, then again
                return await asyncio.wait_for(asyncio.open_connection('127.0.0.1', int(addr[4:]), limit=1 << 22), 0.25)
            if os.path.exists(addr):
                return await asyncio.open_unix_connection(addr, limit=1 << 22)
        except (OSError, asyncio.TimeoutError):
            pass
        return None

    async def connect(self, gen):
        addr, ends = self.addr, time.monotonic() + 20     # (the address as it is now: a later session has another)
        while True:
            if gen != self.generation:
                return
            rw = await self.open_addr(addr)
            if rw:
                break
            if time.monotonic() > ends:
                self.set_state('error', msg='the emulator did not open its socket (%s)' % short(self.stderr_path))
                return
            await asyncio.sleep(0.05)
        r, w = rw
        if gen != self.generation:        # a restart came while this one connected: its connection is not shown
            w.close()
            return
        if self.writer:
            self.writer.close()
        self.writer = w
        self.reader_task = asyncio.get_event_loop().create_task(self.read(r, w))

    async def read(self, r, w):
        try:
            while True:
                head = await r.readexactly(5)
                kind, n = head[:1], struct.unpack('<I', head[1:])[0]
                body = await r.readexactly(n)
                if kind == b'F':
                    if self.writer is not w:
                        continue
                    ms = body[:4]
                    self.frame_times.append(time.monotonic())
                    self.hub.frame(b'\x01' + ms + zlib.compress(body[4:], 1))
                elif kind == b'S':
                    st = json.loads(body)
                    if self.writer is not w:          # an old session's last words
                        continue
                    self.status = st
                    if getattr(self, 'usb_midi', False) and st.get('pid') and st.get('session'):
                        link = os.path.join(LIVE, 'usbmidi.sock')
                        target = 'usbmidi-%d.sock' % st['pid']
                        try:
                            if os.readlink(link) != target:
                                raise OSError
                        except OSError:
                            try:
                                os.unlink(link)
                            except OSError:
                                pass
                            os.symlink(target, link)
                    s = st.get('state')
                    if s in ('ready', 'running'):
                        self.booted = True
                    if s == 'stopped':
                        self.set_state('stopped', msg=st.get('why', ''))
                    else:
                        self.set_state('running' if s == 'running' else 'booting')
                elif kind == b'L':
                    self.hub.log_line(body.decode('utf-8', 'replace'))
                elif kind == b'A':
                    if self.writer is w:
                        self.hub.audio(b'\x02' + body)
        except (asyncio.IncompleteReadError, ConnectionError):
            pass
        if self.writer is w:
            self.writer = None
            if self.state != 'restarting':
                self.set_state('stopped', msg=self.status.get('why', 'the session ended'))
        self.cleanup_sessions()

    def fps(self):
        now = time.monotonic()
        recent = [t for t in self.frame_times if now - t < 2.0]
        return len(recent) / 2.0

    def set_state(self, state, msg=''):
        self.state = state
        self.hub.status(self.status_msg(msg))

    def status_msg(self, msg=''):
        st = self.status
        m = {'t': 'status', 'state': self.state, 'unit_ms': st.get('unit_ms', 0), 'speed': st.get('speed', 0),
             'mips': st.get('mips', 0), 'fps': st.get('unit_fps', 0), 'sent_fps': round(self.fps(), 1),
             'session': st.get('session', 0),
             'booted': self.booted, 'msg': msg, 'sent': self.last_sent}
        # what the emulator says of the keys: the last one handed to the firmware, how many wait in its key queue,
        # how long the key thread has left them there, and where it waits (src/live.c)
        for k in ('last', 'kq', 'pending', 'stuck_ms', 'keythread', 'tx_peak_db', 'tx_rms_db'):
            if k in st:
                m[k] = st[k]
        if self.state == 'running' and st.get('stuck_ms', 0) >= 2000:
            m['msg'] = msg or ('the unit is stuck: its key thread has not taken a key for %.1f s (it waits at %s); '
                               'restart' % (st['stuck_ms'] / 1000.0, st.get('keythread', '?')))
        return m

    def send(self, line):
        if self.writer and self.state == 'running':
            self.writer.write((line + '\n').encode())
            self.last_sent = line
            return True
        return False

    async def reset(self):
        now = time.monotonic()
        if self.lock.locked() or now - self.last_reset < 1.0:
            log('reset: one is under way; this one is left out')
            return
        async with self.lock:
            self.last_reset = now
            if not self.booted or not self.proc or self.proc.poll() is not None:
                log('reset: booting again from the start')
                self.start()
                return
            old = self.status.get('session', 0)
            log('reset: a new session from the booted unit (the old one, %s, is stopped)' % old)
            self.state = 'restarting'
            self.hub.status(self.status_msg('restarting from the booted unit'))
            if self.writer:
                try:
                    self.writer.write(b'quit\n')
                    self.writer.close()
                except Exception:
                    pass
                self.writer = None
            if old and old != self.proc.pid:
                try:
                    os.kill(old, signal.SIGTERM)
                except OSError:
                    pass
            self.status = {}
            self.generation += 1
            await self.connect(self.generation)

    def cleanup_sessions(self):
        """Keep the newest three sessions' folders, and never the one being shown."""
        live = os.path.basename(self.session_dir())
        try:
            ss = sorted((d for d in os.listdir(LIVE) if d.startswith('s-') and d != live),
                        key=lambda d: os.path.getmtime(os.path.join(LIVE, d)))
            for d in ss[:-2]:
                shutil.rmtree(os.path.join(LIVE, d), ignore_errors=True)
        except OSError:
            pass

    def close(self):
        if self.proc and self.proc.poll() is None:
            try:
                os.killpg(self.proc.pid, signal.SIGTERM)
            except (OSError, AttributeError):
                self.proc.terminate()


class Started:
    """One emulator that SpareEmulator started: its process, its socket and its folder."""

    def __init__(self, proc, addr, folder):
        self.proc, self.addr, self.folder = proc, addr, folder

    def alive(self):
        return self.proc.poll() is None


class SpareEmulator(Emulator):
    """For a host with no fork (Windows), where the booted emulator cannot fork sessions. Every session is an emulator
    of its own, on its own copy of the disk (out/live/s-N/, N counting the starts), and one more is kept booted and
    waiting (--live-spare, src/live.c): a restart shows that spare at once, and the next spare boots behind it."""

    def __init__(self, fork_ms, hub):
        super().__init__(fork_ms, hub)
        self.shown = None             # the emulator whose session is shown
        self.spare = None             # the one booting or booted behind it, None while it is being made
        self.spare_task = None
        self.started = []             # every emulator still running
        self.making = set()           # the folders being filled
        self.count = 0
        self.binary = None
        self.closed = False

    def next_folder(self):
        while True:
            self.count += 1
            d = os.path.join(LIVE, 's-%d' % self.count)
            if not os.path.exists(d):
                return d

    def make(self, folder, spare):
        """An emulator in its folder, on its own copy of the disk. The copy is real bytes and takes its time: the
        spare's is made off the event loop."""
        os.makedirs(folder)
        disk = os.path.join(folder, 'disk')
        shutil.copytree(DISK, disk)
        with socket.socket() as s:        # a port nobody has: the emulator listens there a moment later
            s.bind(('127.0.0.1', 0))
            addr = 'tcp:%d' % s.getsockname()[1]
        cmd = self.command(self.binary, disk, folder, addr, spare=spare)
        if self.closed:                   # the server ended while the disk was copied
            raise RuntimeError('the server is ending')
        log('starting', ' '.join(cmd))
        return Started(self.spawn(cmd, folder), addr, folder)

    def show(self, e):
        self.shown, self.proc, self.addr = e, e.proc, e.addr
        self.stderr_path = os.path.join(e.folder, 'stderr.txt')

    def start(self):
        for e in self.started:            # a file of a running emulator cannot be deleted: they end first
            if e.alive():
                e.proc.terminate()
        for e in self.started:
            e.proc.wait()
        self.started, self.spare = [], None
        shutil.rmtree(LIVE, ignore_errors=True)
        os.makedirs(LIVE, exist_ok=True)
        # the emulator runs from its own copy, so a rebuild of op1emu.exe never touches a running view
        self.binary = os.path.join(LIVE, os.path.basename(BIN))
        shutil.copy2(BIN, self.binary)
        e = self.make(self.next_folder(), False)
        self.started.append(e)
        self.show(e)
        self.booted = False
        self.state = 'booting'
        self.status = {}
        self.generation += 1
        asyncio.get_event_loop().create_task(self.connect(self.generation))
        self.spare_task = asyncio.get_event_loop().create_task(self.make_spare())

    async def make_spare(self):
        folder = self.next_folder()
        self.making.add(folder)
        try:
            e = await asyncio.get_event_loop().run_in_executor(None, self.make, folder, True)
        except Exception as err:
            log('the spare could not be started (%s): the next restart boots from the start' % err)
            return
        finally:
            self.making.discard(folder)
        if self.closed:                   # the server ended meanwhile
            e.proc.terminate()
            return
        self.started = [x for x in self.started if x.alive()] + [e]
        self.spare = e

    async def reset(self):
        now = time.monotonic()
        if self.lock.locked() or now - self.last_reset < 1.0:
            log('reset: one is under way; this one is left out')
            return
        async with self.lock:
            self.last_reset = now
            if self.spare_task and not self.spare_task.done():
                self.state = 'restarting'
                self.hub.status(self.status_msg('restarting: the next unit is being started'))
                await self.spare_task
            spare, old = self.spare, self.shown
            if not spare or not spare.alive():
                log('reset: no spare: booting again from the start')
                self.start()
                return
            log('reset: the spare becomes the session (the old one, %s, is stopped)' % old.proc.pid)
            self.state = 'restarting'
            self.hub.status(self.status_msg('restarting from the booted spare'))
            if self.writer:
                try:
                    self.writer.write(b'quit\n')
                    self.writer.close()
                except Exception:
                    pass
                self.writer = None
            self.spare = None
            self.show(spare)
            if old.alive():
                old.proc.terminate()
            self.status = {}
            self.generation += 1
            await self.connect(self.generation)       # a spare still booting takes it when its boot is done
            self.spare_task = asyncio.get_event_loop().create_task(self.make_spare())

    def session_dir(self):
        return self.shown.folder

    def cleanup_sessions(self):
        """The ended sessions: each loses its copy of the disk (real bytes here, no clone), the newest two keep their
        logs and sound, the others go whole. Never the folder being shown, the spare's, or one being filled."""
        keep = {e.folder for e in (self.shown, self.spare) if e} | self.making
        try:
            ended = sorted((int(d[2:]), os.path.join(LIVE, d)) for d in os.listdir(LIVE)
                           if d.startswith('s-') and d[2:].isdigit() and os.path.join(LIVE, d) not in keep)
        except OSError:
            return
        for i, (_, d) in enumerate(ended):
            # off the event loop, and again at the next session's end: a process that has just ended may still hold a file
            path = d if i < len(ended) - 2 else os.path.join(d, 'disk')
            asyncio.get_event_loop().run_in_executor(None, shutil.rmtree, path, True)

    def close(self):
        self.closed = True
        for e in self.started:
            if e.alive():
                e.proc.terminate()


class Client:
    def __init__(self, writer):
        self.writer = writer
        self.frame = None
        self.texts = collections.deque(maxlen=400)
        self.sound = collections.deque(maxlen=200)     # about 2.3 s of 8-block messages
        self.wake = asyncio.Event()
        self.closed = False


class Hub:
    def __init__(self):
        self.clients = set()
        self.last_frame = None
        self.last_status = None
        self.logs = collections.deque(maxlen=300)

    def frame(self, data):
        self.last_frame = data
        for c in self.clients:
            c.frame = data
            c.wake.set()

    def audio(self, data):
        for c in self.clients:
            c.sound.append(data)
            c.wake.set()

    def status(self, st):
        self.last_status = st
        self.text(json.dumps(st))

    def log_line(self, line):
        self.logs.append(line)
        self.text(json.dumps({'t': 'log', 'line': line}))

    def text(self, s):
        for c in self.clients:
            c.texts.append(s)
            c.wake.set()


def ws_frame(opcode, payload):
    n = len(payload)
    if n < 126:
        head = struct.pack('!BB', 0x80 | opcode, n)
    elif n < 65536:
        head = struct.pack('!BBH', 0x80 | opcode, 126, n)
    else:
        head = struct.pack('!BBQ', 0x80 | opcode, 127, n)
    return head + payload


async def ws_read(reader):
    """One whole message: (opcode, payload); fragments joined; None at the end."""
    buf, op0 = b'', None
    while True:
        h = await reader.readexactly(2)
        fin, op, masked, n = h[0] & 0x80, h[0] & 0x0f, h[1] & 0x80, h[1] & 0x7f
        if n == 126:
            n = struct.unpack('!H', await reader.readexactly(2))[0]
        elif n == 127:
            n = struct.unpack('!Q', await reader.readexactly(8))[0]
        if n > 1 << 20:
            return None
        mask = await reader.readexactly(4) if masked else b'\0\0\0\0'
        data = bytearray(await reader.readexactly(n))
        for i in range(n):
            data[i] ^= mask[i & 3]
        if op >= 8:
            return op, bytes(data)
        if op:
            op0 = op
        buf += data
        if fin:
            return op0, buf


class Server:
    def __init__(self, emu, hub):
        self.emu, self.hub = emu, hub

    async def handle(self, reader, writer):
        try:
            head = await reader.readuntil(b'\r\n\r\n')
        except (asyncio.IncompleteReadError, asyncio.LimitOverrunError, ConnectionError):
            writer.close()
            return
        lines = head.decode('latin-1').split('\r\n')
        try:
            method, path, _ = lines[0].split(' ', 2)
        except ValueError:
            writer.close()
            return
        hdr = {}
        for l in lines[1:]:
            if ':' in l:
                k, v = l.split(':', 1)
                hdr[k.strip().lower()] = v.strip()
        path, _, query = path.partition('?')
        for p in PREFIXES:
            if path == p:
                writer.write(('HTTP/1.1 301 Moved\r\nLocation: %s/\r\nContent-Length: 0\r\n\r\n' % p).encode())
                await writer.drain()
                writer.close()
                return
            if path.startswith(p + '/'):
                path = path[len(p):]
        if path.endswith('/ws') and hdr.get('upgrade', '').lower() == 'websocket':
            await self.websocket(reader, writer, hdr)
            return
        if path.endswith('/audio.wav'):
            await self.wav(writer, query)
            return
        await self.static(writer, method, path)

    async def wav(self, writer, query):
        """The last N seconds (?seconds=N, 30 by default) of the session's sound: SPORT0's slots 0 and 1, 16-bit."""
        secs = 30.0
        for kv in query.split('&'):
            if kv.startswith('seconds='):
                try:
                    secs = max(1.0, min(600.0, float(kv[8:])))
                except ValueError:
                    pass
        path = os.path.join(self.emu.session_dir(), 'audio.wav')
        try:
            with open(path, 'rb') as f:
                f.seek(0, 2)
                size = f.tell()
                n = min(size - 44, int(secs * 44100) * 4) // 4 * 4
                f.seek(size - n)
                data = f.read(n)
        except OSError:
            data = b''
        head = (b'RIFF' + struct.pack('<I', 36 + len(data)) + b'WAVEfmt ' + struct.pack('<IHHIIHH', 16, 1, 2, 44100, 176400, 4, 16)
                + b'data' + struct.pack('<I', len(data)))
        name = 'op1-field-emulator-%s.wav' % time.strftime('%Y%m%d-%H%M%S')
        writer.write(('HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: %d\r\nCache-Control: no-cache\r\n'
                      'Content-Disposition: attachment; filename="%s"\r\nConnection: close\r\n\r\n' % (len(head) + len(data), name)).encode()
                     + head + data)
        try:
            await writer.drain()
        except ConnectionError:
            pass
        writer.close()

    async def static(self, writer, method, path):
        rel = path.lstrip('/') or 'index.html'
        if rel.endswith('/'):
            rel += 'index.html'
        full = os.path.realpath(os.path.join(WEB, rel))
        if not full.startswith(os.path.realpath(WEB) + os.sep) or not os.path.isfile(full):
            body = b'not found\n'
            writer.write(b'HTTP/1.1 404 Not Found\r\nContent-Type: text/plain\r\nContent-Length: %d\r\n\r\n' % len(body)
                         + body)
        else:
            body = open(full, 'rb').read()
            ctype = mimetypes.guess_type(full)[0] or 'application/octet-stream'
            if ctype.startswith('text/') or ctype in ('application/javascript', 'application/json', 'image/svg+xml'):
                ctype += '; charset=utf-8'
            writer.write(('HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %d\r\nCache-Control: no-cache\r\n'
                          'Connection: close\r\n\r\n' % (ctype, len(body))).encode()
                         + (body if method != 'HEAD' else b''))
        try:
            await writer.drain()
        except ConnectionError:
            pass
        writer.close()

    async def websocket(self, reader, writer, hdr):
        key = hdr.get('sec-websocket-key', '').encode()
        accept = base64.b64encode(hashlib.sha1(key + GUID).digest()).decode()
        writer.write(('HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n'
                      'Sec-WebSocket-Accept: %s\r\n\r\n' % accept).encode())
        await writer.drain()
        c = Client(writer)
        self.hub.clients.add(c)
        c.texts.append(json.dumps(self.emu.status_msg()))
        for l in list(self.hub.logs)[-100:]:
            c.texts.append(json.dumps({'t': 'log', 'line': l}))
        c.frame = self.hub.last_frame
        c.wake.set()
        sender = asyncio.get_event_loop().create_task(self.sender(c))
        held = set()
        log('viewer connected (%d now)' % len(self.hub.clients))
        try:
            while True:
                m = await ws_read(reader)
                if m is None:
                    break
                op, data = m
                if op == 8:
                    break
                if op == 9:
                    writer.write(ws_frame(10, data))
                    continue
                if op != 1:
                    continue
                try:
                    msg = json.loads(data)
                except ValueError:
                    continue
                t = msg.get('t')
                if t == 'key':
                    k, down = int(msg['key']), bool(msg.get('down'))
                    if self.emu.send('%s %d' % ('down' if down else 'up', k)):
                        (held.add if down else held.discard)(k)
                elif t == 'turn':
                    self.emu.send('turn %d %d' % (int(msg['knob']), int(msg['steps'])))
                elif t == 'reset':
                    held.clear()
                    await self.emu.reset()
        except (asyncio.IncompleteReadError, ConnectionError, KeyError, ValueError, TypeError):
            pass
        for k in held:                      # a viewer that goes leaves no key down
            self.emu.send('up %d' % k)
        c.closed = True
        c.wake.set()
        self.hub.clients.discard(c)
        sender.cancel()
        writer.close()
        log('viewer gone (%d now)' % len(self.hub.clients))

    async def sender(self, c):
        try:
            while not c.closed:
                await c.wake.wait()
                c.wake.clear()
                while c.texts:
                    c.writer.write(ws_frame(1, c.texts.popleft().encode()))
                while c.sound:
                    c.writer.write(ws_frame(2, c.sound.popleft()))
                if c.frame is not None:
                    f, c.frame = c.frame, None
                    c.writer.write(ws_frame(2, f))
                await c.writer.drain()
        except (ConnectionError, asyncio.CancelledError):
            pass


async def status_ticker(emu, hub):
    while True:
        await asyncio.sleep(0.5)
        if emu.status:
            hub.status(emu.status_msg())
        if emu.proc and emu.proc.poll() is not None and emu.state not in ('stopped', 'error'):
            emu.set_state('stopped', msg='the emulator exited (code %s; %s)' % (emu.proc.returncode, short(emu.stderr_path)))


async def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--port', type=int, default=8020)
    ap.add_argument('--bind', default='127.0.0.1')
    ap.add_argument('--fork-ms', type=int, default=6000, help="the unit's time at which a session starts (ms)")
    ap.add_argument('--bin', default=None,
                    help='the emulator to run (emulator/stable/op1emu when it is there, else emulator/op1emu)')
    ap.add_argument('--dir', default=None, help='the working folder (out/live by default); a second server needs its own')
    ap.add_argument('--rom', default=None,
                    help="the boot ROM's own code from the owner's capture (unit/capture/<date>/memory/rom.bin): "
                         "bit-exact library functions; without it, src/rom.c answers (the default)")
    ap.add_argument('--frames', default='auto', choices=('auto', 'full'),
                    help='auto: leave display frames out when the host cannot keep real time; full: all 60 a second')
    ap.add_argument('--usb-midi', action='store_true',
                    help="the unit's USB MIDI on a socket, out/live/usbmidi.sock (the running session's): "
                         "node ../scripts/unit_packs.mjs --socket out/live/usbmidi.sock")
    ap.add_argument('--usb-midi-port', default=None, metavar='NAME',
                    help="the unit's USB MIDI as a CoreMIDI port of this name, for this Mac's apps (e.g. OPF-EMU; a name "
                         "with op-1 in it is refused). Off unless given")
    ap.add_argument('--timing', default=None, choices=('unit', 'dev', 'cpu'),
                    help="realistic timing (the eMMC's waits and the Blackfin+ cycle model, research/emulator.md \"Timing\"): "
                         "threads interleave and costs read as on the unit; about half the speed. Off unless given")
    ap.add_argument('--ldr', default=None, help='the firmware image to boot (the open-field os.ldr)')
    ap.add_argument('--disk', default=None, help='the disk folder to copy for every session (disk/ by default)')
    a = ap.parse_args()
    win = os.name == 'nt'
    if win and (a.usb_midi or a.usb_midi_port):
        sys.exit('--usb-midi and --usb-midi-port are not in the live view on Windows yet '
                 '(the batch emulator has --usb-midi-socket tcp:PORT)')
    global LIVE, LDR, DISK, BIN
    if a.dir:
        LIVE = os.path.abspath(a.dir)
    if a.ldr:
        LDR = os.path.abspath(a.ldr)
    if a.disk:
        DISK = os.path.abspath(a.disk)
    exe = 'op1emu.exe' if win else 'op1emu'
    BIN = os.path.abspath(a.bin) if a.bin else (os.path.join(EMU, 'stable', exe)
                                                 if os.path.exists(os.path.join(EMU, 'stable', exe))
                                                 else os.path.join(EMU, exe))
    if not os.path.exists(BIN):
        sys.exit('no emulator at %s: build it first (%s)' % (BIN, 'win/build.ps1' if win else 'cd %s && make' % EMU))
    if not os.path.exists(LDR):
        sys.exit('no firmware image at %s: give yours with --ldr' % LDR)
    if not os.path.isdir(DISK):
        sys.exit('make the disk first: cd %s && python3 -I tools/make_disk.py' % EMU)
    hub = Hub()
    emu = (SpareEmulator if win else Emulator)(a.fork_ms, hub)
    emu.frames = a.frames
    emu.rom = os.path.abspath(a.rom) if a.rom else None
    emu.usb_midi = a.usb_midi
    emu.usb_midi_port = a.usb_midi_port
    emu.timing = a.timing
    srv = Server(emu, hub)
    emu.start()
    server = await asyncio.start_server(srv.handle, a.bind, a.port, limit=1 << 16)
    log('the live view: http://%s:%d/' % ('localhost' if a.bind in ('127.0.0.1', '0.0.0.0') else a.bind, a.port))
    loop = asyncio.get_running_loop()
    loop.create_task(status_ticker(emu, hub))
    stop = asyncio.Event()
    for s in (signal.SIGINT, signal.SIGTERM):
        try:
            loop.add_signal_handler(s, stop.set)
        except NotImplementedError:      # Windows
            signal.signal(s, lambda *_: loop.call_soon_threadsafe(stop.set))
    try:
        await stop.wait()
    finally:
        emu.close()
    server.close()


if __name__ == '__main__':
    asyncio.run(main())
