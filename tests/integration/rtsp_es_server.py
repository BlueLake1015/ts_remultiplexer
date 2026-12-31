"""A small RTSP server that behaves like a camera: H.264 and AAC as separate RTP
streams over TCP, digest authentication, sender reports. FFmpeg makes the RTP."""
import hashlib, os, re, socket, struct, subprocess, tempfile, threading, time


class Server:
    def __init__(self, media, port):
        self.stop = False
        self.udp = [socket.socket(socket.AF_INET, socket.SOCK_DGRAM) for _ in range(4)]
        # FFmpeg sends RTCP to the port after that of the data: pairs are needed
        for base in range(port + 1, port + 60, 4):
            try:
                for i, s in enumerate(self.udp):
                    s.bind(('127.0.0.1', base + i))
                break
            except OSError:
                self.udp = [socket.socket(socket.AF_INET, socket.SOCK_DGRAM) for _ in range(4)]
        v, a = self.udp[0].getsockname()[1], self.udp[2].getsockname()[1]
        self.sdp_file = os.path.join(tempfile.gettempdir(), 'tsr-es-%d.sdp' % port)
        self.ff = subprocess.Popen(['ffmpeg', '-hide_banner', '-loglevel', 'error', '-re', '-stream_loop', '-1', '-i', media, '-map', '0:v', '-c', 'copy', '-f', 'rtp', 'rtp://127.0.0.1:%d' % v,
                                    '-map', '0:a', '-c', 'copy', '-f', 'rtp', 'rtp://127.0.0.1:%d' % a], stdin=subprocess.DEVNULL, stdout=open(self.sdp_file, 'w'), stderr=open(self.sdp_file + '.err', 'w'))
        for s in self.udp:
            s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 << 20)
        self.srv = socket.create_server(('127.0.0.1', port))
        self.port = port
        threading.Thread(target=self.main, daemon=True).start()

    def trouble(self):
        """What went wrong within the camera itself, not in what is tested."""
        return open(self.sdp_file + '.err').read()[:300]

    def close(self):
        self.stop = True
        self.ff.kill()
        self.ff.wait()
        self.srv.close()
        for s in self.udp:
            s.close()
        for f in (self.sdp_file, self.sdp_file + '.err'):
            if os.path.exists(f):
                os.unlink(f)

    def main(self):
        while not self.stop:
            try:
                c, _ = self.srv.accept()
            except OSError:
                return
            threading.Thread(target=self.client, args=(c,), daemon=True).start()

    def client(self, c):
        try:
            self.talk(c)
        except OSError:  # the client has left
            pass

    def talk(self, c):
        lock, play = threading.Lock(), []

        def pump(i, ch):
            self.udp[i].settimeout(1)
            while not self.stop:
                try:
                    d = self.udp[i].recv(3000)
                    with lock:
                        c.sendall(b'$' + bytes([ch]) + struct.pack('>H', len(d)) + d)
                except socket.timeout:
                    pass
                except OSError:
                    return
        buf = b''
        while not self.stop:
            while b'\r\n\r\n' not in buf:
                d = c.recv(4096)
                if not d:
                    return
                buf += d
            head, buf = buf.split(b'\r\n\r\n', 1)
            h = head.decode()
            m, uri = h.split()[:2]
            seq = re.search(r'CSeq: *(\d+)', h, re.I).group(1)
            extra, body = '', ''
            a = re.search(r'response="(\w+)"', h)
            md5 = lambda s: hashlib.md5(s.encode()).hexdigest()
            want = md5(md5('user:cam:secret') + ':abc123:' + md5('%s:%s' % (m, uri)))
            if m != 'OPTIONS' and (not a or a.group(1) != want):
                c.sendall(('RTSP/1.0 401 Unauthorized\r\nCSeq: %s\r\nWWW-Authenticate: Digest realm="cam", nonce="abc123"\r\n\r\n' % seq).encode())
                continue
            if m == 'DESCRIBE':
                for _ in range(100):
                    if os.path.exists(self.sdp_file) and 'config' in open(self.sdp_file).read():
                        break
                    time.sleep(0.1)
                out, n = [], 0
                for l in open(self.sdp_file).read().split('SDP:')[-1].splitlines():
                    if not l:
                        continue
                    if l.startswith('m='):
                        l = re.sub(r' \d+ RTP', ' 0 RTP', l)
                        out += [l, 'a=control:track%d' % n]
                        n += 1
                    else:
                        out.append(l)
                body = '\r\n'.join(out) + '\r\n'
                extra = 'Content-Type: application/sdp\r\nContent-Length: %d\r\n' % len(body)
            elif m == 'SETUP':
                t = int(uri[-1])
                extra = 'Transport: RTP/AVP/TCP;unicast;interleaved=%d-%d\r\nSession: 77;timeout=60\r\n' % (t * 2, t * 2 + 1)
                play.append(t)
            r = 'RTSP/1.0 200 OK\r\nCSeq: %s\r\n%s\r\n%s' % (seq, extra, body)
            with lock:
                c.sendall(r.encode())
            if m == 'PLAY':
                for t in play:
                    for k in (0, 1):
                        threading.Thread(target=pump, args=(t * 2 + k, t * 2 + k), daemon=True).start()
