"""Helpers of the integration tests: an engine of its own for each test, signal
sources from FFmpeg, and an independent opinion from TSDuck and FFprobe."""
import json, os, re, shutil, signal, socket, subprocess, sys, tempfile, threading, time, urllib.error, urllib.request

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..'))
WIN = sys.platform == 'win32'
BIN = os.path.abspath(os.environ.get('TSREMUXD', os.path.join(ROOT, 'build', 'bin', 'tsremuxd')))
MEDIA = os.environ.get('TSR_MEDIA', os.path.join(tempfile.gettempdir(), 'tsremux-media'))
_lock = threading.Lock()
_next = [int(os.environ.get('TSR_PORT_BASE', '24000'))]


def tool_env():
    env = dict(os.environ)
    t = os.environ.get('TSDUCK')  # unpacked package, when TSDuck is not installed
    if t:
        env['LD_LIBRARY_PATH'] = t + '/lib'
        env['TSPLUGINS_PATH'] = t + '/lib/tsduck'
        env['PATH'] = t + '/bin' + os.pathsep + env['PATH']
    return env


def have_tsduck():
    return shutil.which('tsp', path=tool_env()['PATH']) is not None


class Fail(Exception):
    pass


def check(cond, text, *more):
    if not cond:
        raise Fail(text + ''.join(' ' + str(m)[:600] for m in more))


def check_private(path):
    """Only the owner and the administrators may read the file."""
    if WIN:
        s = subprocess.run(['powershell', '-NoProfile', '-Command', "(Get-Acl -LiteralPath '%s').Sddl" % path], stdout=subprocess.PIPE).stdout.decode().strip()
        owner, acl = re.match(r'O:(.+?)G:.+?D:(.*)', s).groups()
        who = set(re.findall(r'\(A;[^)]*;([^;)]+)\)', acl))
        check(acl.startswith('P') and who and who <= {'SY', 'BA', 'OW', 'LA', owner}, 'rights of', path, s)
    else:
        check(os.stat(path).st_mode & 0o777 == 0o600, 'rights of', path, oct(os.stat(path).st_mode))


def make_media():
    """Two streams of 60 s: one service, and three services with other codecs."""
    os.makedirs(MEDIA, exist_ok=True)
    ff = ['ffmpeg', '-hide_banner', '-loglevel', 'error', '-y']
    jobs = {
        'spts.ts': ['-f', 'lavfi', '-i', 'testsrc2=s=720x576:r=25', '-f', 'lavfi', '-i', 'sine=f=440:r=48000', '-t', '60', '-c:v', 'libx264', '-preset', 'ultrafast',
                    '-b:v', '2M', '-maxrate', '2M', '-bufsize', '1M', '-g', '25', '-bf', '2', '-c:a', 'aac', '-b:a', '128k', '-metadata', 'service_name=Alpha TV',
                    '-metadata', 'service_provider=Prov A', '-metadata:s:a', 'language=eng', '-muxrate', '3M', '-mpegts_service_id', '101',
                    '-mpegts_pmt_start_pid', '256', '-mpegts_start_pid', '257', '-f', 'mpegts'],
        'mpts.ts': ['-f', 'lavfi', '-i', 'testsrc2=s=720x576:r=25', '-f', 'lavfi', '-i', 'sine=f=600:r=48000', '-f', 'lavfi', '-i', 'testsrc=s=640x360:r=25', '-f', 'lavfi',
                    '-i', 'sine=f=800:r=48000', '-f', 'lavfi', '-i', 'sine=f=300:r=48000', '-t', '60', '-map', '0:v', '-map', '1:a', '-map', '2:v', '-map', '3:a', '-map', '4:a',
                    '-c:v:0', 'mpeg2video', '-b:v:0', '3M', '-maxrate:v:0', '3M', '-bufsize:v:0', '1.8M', '-g', '12', '-c:a:0', 'mp2', '-b:a:0', '192k',
                    '-c:v:1', 'libx264', '-preset', 'ultrafast', '-b:v:1', '1500k', '-maxrate:v:1', '1500k', '-bufsize:v:1', '700k', '-g', '25', '-c:a:1', 'ac3', '-b:a:1', '192k',
                    '-c:a:2', 'mp2', '-b:a:2', '128k', '-program', 'title=Multi One:program_num=1:st=0:st=1', '-program', 'title=Multi Zwei ÄÖ:program_num=2:st=2:st=3',
                    '-program', 'title=Radio Three:program_num=3:st=4', '-muxrate', '8M', '-f', 'mpegts'],
        'hevc.ts': ['-f', 'lavfi', '-i', 'testsrc2=s=640x360:r=25', '-f', 'lavfi', '-i', 'sine=f=500:r=48000', '-t', '60', '-c:v', 'libx265', '-preset', 'ultrafast', '-x265-params',
                    'log-level=error:keyint=25', '-b:v', '1M', '-c:a', 'aac', '-b:a', '96k', '-muxrate', '2500k', '-f', 'mpegts'],
    }
    jobs['backup.ts'] = [*jobs['spts.ts'][:-8], '-mpegts_service_id', '9', '-mpegts_pmt_start_pid', '1000', '-mpegts_start_pid', '1010', '-f', 'mpegts']
    ps = []
    for name, a in jobs.items():
        p = os.path.join(MEDIA, name)
        if not os.path.exists(p):
            ps.append((p, subprocess.Popen(ff + a + [p + '.part'])))
    for p, x in ps:
        check(x.wait() == 0, 'FFmpeg could not make', p)
        os.rename(p + '.part', p)
    if not os.path.exists(os.path.join(MEDIA, 'spts.mp4')):  # with the AAC configuration that RTP needs
        subprocess.run(ff + ['-i', os.path.join(MEDIA, 'spts.ts'), '-c', 'copy', '-bsf:a', 'aac_adtstoasc', os.path.join(MEDIA, 'spts.mp4')], check=True)


def free(port):
    for kind in (socket.SOCK_STREAM, socket.SOCK_DGRAM):
        with socket.socket(socket.AF_INET, kind) as s:
            if WIN:
                s.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
            try:
                s.bind(('', port))
            except OSError:
                return False
    return True


class Engine:
    def __init__(self, name, system=None, data=None):
        with _lock:
            while not all(free(_next[0] + n) for n in range(40)):  # other programs have ports as well
                _next[0] += 100
            self.base = _next[0]
            _next[0] += 100
        self.name = name
        self.dir = data or tempfile.mkdtemp(prefix='tsr-%s-' % name)
        self.procs = []
        self.log = os.path.join(self.dir, 'log')
        self.system = {'web_bind': '127.0.0.1', 'web_port': self.port(0), 'media_bind': '127.0.0.1', 'media_port': self.port(1), 'rtsp_port': self.port(2), 'rtmp_port': self.port(3)}
        self.system.update(system or {})
        self.daemon = None
        if not data:
            subprocess.run([BIN, '-d', self.dir, '--set-password', 'admin'], input=b'integration\n', stderr=subprocess.DEVNULL, check=True)
            with open(os.path.join(self.dir, 'config.json'), 'w') as f:
                json.dump({'system': self.system}, f)
        self.start()

    def port(self, n):
        return self.base + n

    def path(self, n):
        return os.path.join(self.dir, n)

    def start(self):
        self.daemon = subprocess.Popen([BIN, '-d', self.dir], stderr=open(self.log, 'ab'), stdout=subprocess.DEVNULL, creationflags=subprocess.CREATE_NEW_PROCESS_GROUP if WIN else 0)
        self.token = None
        for _ in range(100):
            try:
                self.token = self.call('POST', '/api/login', {'user': 'admin', 'password': 'integration'})['token']
                return
            except (OSError, Fail) as e:
                last = e
                check(self.daemon.poll() is None, 'the engine has ended:', open(self.log, errors='replace').read()[-800:])
                time.sleep(0.1)
        raise Fail('no login: %r; log: %s' % (last, open(self.log, errors='replace').read()[-700:]))

    def stop(self):
        if self.daemon and self.daemon.poll() is None:
            self.daemon.send_signal(signal.CTRL_BREAK_EVENT if WIN else signal.SIGTERM)
            try:
                self.daemon.wait(15)
            except subprocess.TimeoutExpired:
                self.daemon.kill()
                raise Fail('the engine does not end')
        code = self.daemon.returncode
        check(code == 0, 'exit code', code, open(self.log, errors='replace').read()[-3000:])

    def close(self, keep=False):
        for p in self.procs:
            if p.poll() is None:
                p.kill()
        for p in self.procs:
            p.wait()
        try:
            self.stop()
        finally:
            if not keep:
                shutil.rmtree(self.dir, ignore_errors=True)

    def call(self, method, path, body=None, raw=False, status=None):
        data = body if isinstance(body, bytes) else json.dumps(body).encode() if body is not None else None
        rq = urllib.request.Request('http://127.0.0.1:%d%s' % (self.system['web_port'], path), data=data, method=method)
        if self.token:
            rq.add_header('Authorization', 'Bearer ' + self.token)
        try:
            with urllib.request.urlopen(rq, timeout=30) as r:
                b, st = r.read(), r.status
        except urllib.error.HTTPError as e:
            b, st = e.read(), e.code
        if status is not None:
            check(st == status, '%s %s: status %d instead of %d' % (method, path, st, status), b)
        else:
            check(st < 400, '%s %s: status %d' % (method, path, st), b)
        return b if raw else json.loads(b)

    def input(self, id, *urls, **kw):
        src = [u if isinstance(u, dict) else {'url': u} for u in urls]
        return self.call('POST', '/api/inputs', dict({'id': id, 'sources': src}, **kw))

    def output(self, id, dest, services=None, **kw):
        dst = [d if isinstance(d, dict) else {'url': d} for d in (dest if isinstance(dest, list) else [dest])]
        o = {'id': id, 'destinations': dst}
        if services is not None:
            o['services'] = [s if isinstance(s, dict) else {'input': s} for s in services]
        o.update(kw)
        return self.call('POST', '/api/outputs', o)

    def status(self, kind, id):
        return self.call('GET', '/api/%s/%s/status' % (kind, id))

    def run(self, cmd, **kw):
        p = subprocess.Popen(cmd, env=tool_env(), stdin=subprocess.DEVNULL, stdout=kw.pop('stdout', subprocess.DEVNULL), stderr=kw.pop('stderr', subprocess.DEVNULL), **kw)
        self.procs.append(p)
        return p

    def send(self, media, n):
        """Plays a file in a loop to a UDP port, packet by packet, at its own speed."""
        return self.run(['tsp', '-I', 'file', '--infinite', os.path.join(MEDIA, media), '-P', 'regulate', '-O', 'ip', '127.0.0.1:%d' % self.port(n)])

    def wait(self, what, fn, secs=20):
        end = time.time() + secs
        last = None
        while time.time() < end:
            try:
                last = fn()
                if last:
                    return last
            except (Fail, KeyError, IndexError, OSError) as e:
                last = e
            time.sleep(0.2)
        raise Fail('waited %d s for %s; log: %s' % (secs, what, open(self.log, errors='replace').read()[-700:])) from (last if isinstance(last, Exception) else None)

    def wait_input(self, id, programs=1, secs=25):
        def ok():
            s = self.status('inputs', id)
            return s['receiving'] and len([p for p in s['programs'] if p['streams']]) >= programs and s
        return self.wait('input ' + id, ok, secs)


def file_url(path):
    return 'file://' + ('/' + path.replace('\\', '/') if WIN else path)


def media(name):
    return file_url(os.path.join(MEDIA, name))


def tsp(*a, **kw):
    r = subprocess.run(['tsp'] + list(a), env=tool_env(), stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=kw.get('timeout', 60))
    return r.stdout.decode(errors='replace')


def analyze(path, *extra):
    """TSDuck's view of a file: (stream, services by id, pids by number)."""
    r = subprocess.run(['tsanalyze', '--normalized', path], env=tool_env(), stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60).stdout.decode(errors='replace')
    ts, sv, pid = {}, {}, {}
    for l in r.splitlines():
        kind, _, rest = l.partition(':')
        d = {}
        for f in rest.split(':'):
            k, _, v = f.partition('=')
            d[k] = v if _ else True
        if kind == 'ts':
            ts = d
        elif kind == 'service':
            d['name'] = rest.split('name=', 1)[1] if 'name=' in rest else ''
            sv[int(d['id'])] = d
        elif kind == 'pid':
            pid[int(d['pid'])] = d
    check(ts, 'tsanalyze says nothing about', path, r)
    return ts, sv, pid


def pcr_ok(path, bitrate, ticks=27, skip=20000):
    """All PCRs of a constant bit rate file within so many 27 MHz ticks (27: 1 us)."""
    o = tsp('-I', 'file', path, '-P', 'skip', str(skip), '-P', 'pcrverify', '--absolute', '--jitter-max', str(ticks), '--bitrate', str(bitrate), '-O', 'drop')
    n = int(o.split('pcrverify: ')[-1].split(' PCR OK')[0].replace(',', '')) if ' PCR OK' in o else 0
    check(n > 50 and ' OK, 0 with jitter' in o, 'PCR jitter:', o)
    return n


def scrambled(path, pid):
    """(clear, scrambled) packets with payload of a PID."""
    n = [0, 0]
    for p in packets(path):
        if ((p[1] & 31) << 8 | p[2]) == pid and p[3] & 0x10:
            n[p[3] >> 6 != 0] += 1
    return n


def packets(path):
    d = open(path, 'rb').read()
    return (d[i:i + 188] for i in range(0, len(d) - 187, 188))


def check_parity(d):
    """The Reed-Solomon parity of packets of 204 bytes, straight from the definition."""
    check(len(d) >= 204 and len(d) % 204 == 0 and all(d[i] == 0x47 for i in range(0, len(d), 204)), 'framing')
    ex, x = [], 1
    for i in range(255):
        ex.append(x)
        x <<= 1
        x ^= 0x11d if x & 256 else 0
    lg = {v: i for i, v in enumerate(ex)}
    for i in range(0, len(d), 204):
        for root in range(16):
            s = 0
            for b in d[i:i + 204]:
                s = (ex[(lg[s] + root) % 255] if s else 0) ^ b
            check(s == 0, 'syndrome', i, root, s)


def rtsp_read(url, secs):
    """Plays an RTSP stream over TCP and returns the sequence numbers and the payload of its RTP packets, as they are."""
    host, port = re.match(r'rtsp://([^:/]+):(\d+)', url).groups()
    with socket.create_connection((host, int(port)), 10) as c:
        f, seqs, data = c.makefile('rb'), [], []

        def ask(n, method, uri, extra=''):
            c.sendall(('%s %s RTSP/1.0\r\nCSeq: %d\r\n%s\r\n' % (method, uri, n, extra)).encode())
            line, h = f.readline(), {}
            for l in iter(f.readline, b'\r\n'):
                check(l, 'RTSP: no answer to', method)
                k, _, v = l.decode().partition(':')
                h[k.lower()] = v.strip()
            check(b' 200 ' in line, 'RTSP', method, line)
            return h, f.read(int(h.get('content-length', 0))).decode()
        h, sdp = ask(1, 'DESCRIBE', url, 'Accept: application/sdp\r\n')
        track = re.findall(r'a=control:(\S+)', sdp)[-1]
        base = h.get('content-base', url).rstrip('/')
        h, _ = ask(2, 'SETUP', track if '://' in track else base + '/' + track, 'Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n')
        ask(3, 'PLAY', base, 'Session: %s\r\n' % h['session'].split(';')[0])
        end = time.time() + secs
        while time.time() < end:
            x = f.read(4)
            check(len(x) == 4 and x[0] == 0x24, 'RTSP: interleaved data', x)
            p = f.read(x[2] << 8 | x[3])
            if x[1] == 0:
                seqs.append(p[2] << 8 | p[3])
                data.append(p[12:])
    return seqs, b''.join(data)


def rtsp_receive(port, secs):
    """An RTSP server that lets one sender publish over TCP. Returns the same as rtsp_read."""
    seqs, data = [], []
    with socket.create_server(('127.0.0.1', port)) as srv:
        srv.settimeout(20)
        c = srv.accept()[0]
    with c:
        c.settimeout(10)
        f, end = c.makefile('rb'), None
        while end is None or time.time() < end:
            x = f.read(1)
            check(x, 'RTSP: the sender has left')
            if x == b'$':
                h = f.read(3)
                p = f.read(h[1] << 8 | h[2])
                if h[0] == 0:
                    seqs.append(p[2] << 8 | p[3])
                    data.append(p[12:])
                continue
            method, h = (x + f.readline()).split()[0], {}
            for l in iter(f.readline, b'\r\n'):
                k, _, v = l.decode().partition(':')
                h[k.lower()] = v.strip()
            f.read(int(h.get('content-length', 0)))
            r = 'RTSP/1.0 200 OK\r\nCSeq: %s\r\nSession: 5\r\n' % h['cseq']
            if method == b'SETUP':
                check('TCP' in h['transport'], 'RTSP transport', h['transport'])
                r += 'Transport: RTP/AVP/TCP;unicast;interleaved=0-1;mode=record\r\n'
            c.sendall((r + '\r\n').encode())
            if method == b'RECORD':
                end = time.time() + secs
    return seqs, b''.join(data)


def cc_ok(path):
    o = tsp('-I', 'file', path, '-P', 'continuity', '-O', 'drop')
    check('missing' not in o and 'discont' not in o.lower(), 'continuity:', o)


def probe(url, *opts, **kw):
    r = subprocess.run(['ffprobe', '-hide_banner', '-loglevel', 'error', *opts, '-show_entries', 'stream=codec_name,codec_type,width,height,sample_rate:format=format_name', '-of', 'json', url],
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=kw.get('timeout', 40))
    j = json.loads(r.stdout or b'{}')
    check(j.get('streams'), 'ffprobe finds nothing at', url, r.stderr.decode(errors='replace')[-500:])
    seen, l = set(), []
    for s in j['streams']:
        if s.get('codec_name') and s['codec_name'] not in seen:
            seen.add(s['codec_name'])
            l.append(s['codec_name'])
    return sorted(l)


def decode_errors(url, secs=8, *opts):
    """Decodes a stream and returns (frames, messages about broken data)."""
    r = subprocess.run(['ffmpeg', '-hide_banner', '-nostats', '-loglevel', 'warning', *opts, '-i', url, '-map', '0:v:0?', '-map', '0:a:0?', '-t', str(secs), '-progress', 'pipe:1', '-f', 'null', '-'],
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE, stdin=subprocess.DEVNULL, timeout=60)
    frames = [int(l[6:]) for l in r.stdout.decode().splitlines() if l.startswith('frame=')]
    # Each fault counts once. FFmpeg reads the end of a file several times for its length and
    # each time reports the last PES, which a stopped recording cuts off.
    bad = [l for l in dict.fromkeys(r.stderr.decode(errors='replace').splitlines()) if any(w in l for w in ('corrupt', 'damaged', 'error while', 'Invalid data', 'concealing'))]
    return (frames[-1] if frames else 0), bad
