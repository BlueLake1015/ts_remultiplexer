"""The tests themselves. Each returns a line about what was seen, or raises Fail."""
import concurrent.futures, contextlib, json, os, socket, subprocess, time, urllib.request
import cert
from lib import *

CASES = {}


def case(f):
    CASES[f.__name__] = f
    return f


@contextlib.contextmanager
def engine(name, **kw):
    e = Engine(name, **kw)
    ok = False
    try:
        yield e
        ok = True
    finally:
        try:
            e.close()
        except Exception:
            if ok:
                raise


def record(e, path, secs):
    """Lets a file destination fill up."""
    time.sleep(secs)
    e.wait('recording', lambda: os.path.getsize(path) > 200000)


def udp(e, n):
    return 'udp://127.0.0.1:%d' % e.port(n)


@case
def remux_cbr():
    """Services of two inputs in one stream: tables, PCR, continuity, decoding."""
    with engine('cbr') as e:
        e.input('a', udp(e, 10))
        e.input('m', udp(e, 11))
        e.send('spts.ts', 10)
        e.send('mpts.ts', 11)
        e.wait_input('a'), e.wait_input('m', 3)
        f = e.path('out.ts')
        e.output('o', file_url(f), [{'input': 'a', 'sid': 1001, 'name': 'Néw', 'provider': 'P', 'lcn': 7}, {'input': 'm', 'program': 1}, {'input': 'm', 'program': 3}],
                 bitrate=12000000, tsid=77, onid=88, network_id=99, network_name='Test Net')
        record(e, f, 16)
        s = e.status('outputs', 'o')
        e.close(keep=True)
        ts, sv, pid = analyze(f)
        check(set(sv) == {1001, 1, 3}, 'services', sv)
        check(sv[1001]['name'] == 'Néw' and sv[1001]['provider'] == 'P' and sv[1]['name'] == 'Multi One', 'names', sv)
        check(ts['id'] == '77' and sv[1]['orignetwid'] == '88' and sv[1001]['lcn'] == '7', 'ids', ts, sv[1001])
        check(ts['unreferencedpids'] == '0' and ts['transporterrors'] == '0', 'stream', ts)
        check(abs(int(ts['bitrate']) - 12000000) < 1000, 'bit rate from the PCRs', ts['bitrate'])
        for p in (0, 16, 17, 18, 20):
            check(p in pid, 'PID missing', p)
        n = pcr_ok(f, 12000000)
        cc_ok(f)
        check(s['prio1'] == 0, 'TR 101 290', [t for t in s['tr101290'] if t['active']])
        for p, v in (('1001', 1), ('1', 1), ('3', 0)):
            fr, bad = decode_errors(f, 8, '-ss', '2')
            check(not v or fr > 150, 'frames', fr)
            check(len(bad) <= 1, 'decoding', bad)
        return '%d PCRs within 1 us' % n


@case
def remux_vbr():
    """Variable bit rate: no stuffing, clocks kept."""
    with engine('vbr') as e:
        e.input('m', udp(e, 10))
        e.send('mpts.ts', 10)
        e.wait_input('m', 3)
        f = e.path('out.ts')
        e.output('o', file_url(f), [{'input': 'm', 'program': 2}], rate_mode='vbr', bitrate=0)
        record(e, f, 12)
        e.close(keep=True)
        ts, sv, pid = analyze(f)
        check(set(sv) == {2} and 'ÄÖ' in sv[2]['name'], 'services', sv)
        check(8191 not in pid, 'null packets')
        cc_ok(f)
        fr, bad = decode_errors(f, 6, '-ss', '1')
        check(fr > 120 and len(bad) <= 1, 'decoding', fr, bad)
        return '%s bit/s' % ts['bitrate']


@case
def passthrough():
    """A whole stream passes, without one PID, with a new bit rate."""
    with engine('pass') as e:
        e.input('m', udp(e, 10))
        e.send('mpts.ts', 10)
        e.wait_input('m', 3)
        f = e.path('out.ts')
        e.output('o', file_url(f), mode='passthrough', input='m', bitrate=9000000, drop_pids=[260])
        record(e, f, 12)
        e.close(keep=True)
        ts, sv, pid = analyze(f)
        check(set(sv) == {1, 2, 3} and int(pid.get(260, {'packets': 0})['packets']) == 0 and 256 in pid, 'content', sorted(pid), sorted(sv))
        pcr_ok(f, 9000000)
        cc_ok(f)


@case
def pids():
    """Remapping, filtering and multiplying of PIDs."""
    with engine('pids') as e:
        e.input('m', media('mpts.ts'))
        e.wait_input('m', 3)
        f = e.path('out.ts')
        e.output('o', file_url(f), [{'input': 'm', 'program': 1, 'pmt_pid': 500, 'other_streams': False, 'streams': [{'pid': 256, 'out': [600]}, {'pid': 257, 'out': [601, 602]}]},
                                      {'input': 'm', 'program': 2, 'streams': [{'pid': 259, 'enabled': False}]}],
                 pids=[{'input': 'm', 'pid': 260, 'out': [700, 701]}], bitrate=10000000)
        record(e, f, 8)
        e.close(keep=True)
        ts, sv, pid = analyze(f)
        want = {0, 16, 17, 18, 20, 500, 600, 601, 602, 700, 701, 258, 4097, 8191}
        check(set(pid) == want, 'PIDs', sorted(pid), 'instead of', sorted(want))
        check(sv[1]['pmtpid'] == '500' and sv[1]['pcrpid'] == '600' and sv[1]['pidlist'] == '500,600,601,602', 'service 1', sv[1])
        check(abs(int(pid[601]['packets']) - int(pid[602]['packets'])) <= 2 and pid[601]['packets'] != '0', 'copies of the audio')
        check(abs(int(pid[700]['packets']) - int(pid[701]['packets'])) <= 2, 'copies of the raw PID')
        cc_ok(f)


@case
def rtp_204():
    """RTP and packets of 204 bytes with Reed-Solomon parity, out and in again."""
    with engine('rtp') as e:
        e.input('a', media('spts.ts'))
        e.wait_input('a')
        f, g = e.path('raw204.ts'), e.path('back.ts')
        e.output('o', [{'url': 'rtp://127.0.0.1:%d' % e.port(10)}, {'url': 'udp://127.0.0.1:%d' % e.port(11), 'packet_size': 204}, {'url': file_url(f), 'packet_size': 204}], ['a'], bitrate=4000000)
        e.input('r', 'rtp://127.0.0.1:%d' % e.port(10))
        e.input('u', udp(e, 11))
        r, u = e.wait_input('r'), e.wait_input('u')
        check(u['sources'][0]['packet_size'] == 204, 'packet size', u['sources'])
        e.output('b', file_url(g), [{'input': 'r'}, {'input': 'u', 'sid': 2}], bitrate=8000000)
        time.sleep(8)
        r = e.status('inputs', 'r')
        check(r['sources'][0]['rtp_received'] > 1000 and r['sources'][0]['rtp_lost'] == 0, 'RTP', r['sources'])
        check(r['cc_errors'] == 0, 'continuity', r['cc_errors'])
        e.close(keep=True)
        check_parity(open(f, 'rb').read(204 * 50))
        ts, sv, pid = analyze(g)
        check(len(sv) == 2, 'services', sv)
        cc_ok(g)


@case
def rtsp():
    """RTSP server to FFmpeg over TCP and UDP, to an input, and publishing."""
    with engine('rtsp') as e:
        e.input('a', media('spts.ts'))
        e.wait_input('a')
        u = 'rtsp://127.0.0.1:%d/live/a' % e.system['rtsp_port']
        e.output('o', {'url': 'rtsp://:%d/live/a' % e.system['rtsp_port'], 'listen': True}, ['a'], bitrate=4000000)
        time.sleep(1.5)
        for t in ('tcp', 'udp'):
            p = probe(u, '-rtsp_transport', t)
            check({'aac', 'h264'} <= set(p), 'streams over', t, p)
        for t in ('tcp', 'udp'):
            e.input('back' + t, {'url': u, 'transport': t})
        for t in ('tcp', 'udp'):
            s = e.wait_input('back' + t)
        time.sleep(3)
        s = e.status('inputs', 'backtcp')
        check(s['cc_errors'] == 0, 'continuity', s['cc_errors'])
        return s['sources'][0]['info']


@case
def rtsp_204():
    """RTSP with packets of 204 bytes, served and published: a constant bit rate with all null packets."""
    with engine('rtsp204') as e, concurrent.futures.ThreadPoolExecutor() as ex:
        e.input('a', media('spts.ts'))
        e.wait_input('a')
        url = 'rtsp://127.0.0.1:%d/' % e.system['rtsp_port']
        # what is on the wire, without FFmpeg: over RTSP it takes any 0x47 among the parity bytes for the next packet
        got = {n: ex.submit(rtsp_receive, e.port(20 + n % 7), 10) for n in (188, 204)}
        for n in (188, 204):
            e.output('o%d' % n, [{'url': 'rtsp://:%d/s%d' % (e.system['rtsp_port'], n), 'listen': True, 'packet_size': n},
                                 {'url': 'rtsp://127.0.0.1:%d/p' % e.port(20 + n % 7), 'packet_size': n}], ['a'], bitrate=6000000)
        for t in ('tcp', 'udp'):
            e.input('back' + t, {'url': url + 's204', 'transport': t})
        for t in ('tcp', 'udp'):
            e.wait_input('back' + t)
        runs = [(n, 'published', got[n]) for n in got] + [(n, 'served', ex.submit(rtsp_read, url + 's%d' % n, 10)) for n in got]
        share = {}
        for n, how, r in runs:
            seqs, d = r.result()
            check(len(seqs) > 1000 and all((b - a) & 0xffff == 1 for a, b in zip(seqs, seqs[1:])), 'RTP packets', n, how, len(seqs))
            check(len(d) % n == 0 and all(d[i] == 0x47 for i in range(0, len(d), n)), 'framing', n, how)
            f = e.path('%s%d.ts' % (how, n))
            open(f, 'wb').write(b''.join(d[i:i + 188] for i in range(0, len(d), n)))
            pcr_ok(f, 6000000, skip=2000)  # exact only if not a single packet is missing
            cc_ok(f)
            fr, bad = decode_errors(f, 6, '-ss', '1')
            check(fr > 120 and len(bad) <= 1, 'decoding', n, how, fr, bad)
            pid = analyze(f)[2]
            share[n, how] = int(pid[8191]['packets']) * n / len(d) if 8191 in pid else 0
            if n == 204:
                check_parity(d[:204 * 50])
        check(min(share.values()) > 0.3 and max(share.values()) - min(share.values()) < 0.03, 'null packets', share)
        for t in ('tcp', 'udp'):
            s = e.status('inputs', 'back' + t)
            check(s['sources'][0]['packet_size'] == 204 and s['cc_errors'] == 0, t, s['sources'], s['cc_errors'])
            check(abs(s['bitrate'] - 6000000) < 200000, 'bit rate over ' + t, s['bitrate'])
        return 'null packets: ' + ', '.join('%d %s %.0f %%' % (*k, v * 100) for k, v in share.items())


@case
def rtsp_es():
    """RTSP with elementary streams (H.264, AAC), as cameras send them."""
    import rtsp_es_server
    with engine('rtspes') as e:
        s = rtsp_es_server.Server(os.path.join(MEDIA, 'spts.mp4'), e.port(20))
        try:
            e.input('cam', {'url': 'rtsp://user:secret@127.0.0.1:%d/cam' % e.port(20), 'transport': 'tcp'})
            e.wait('both streams', lambda: len(e.wait_input('cam')['programs'][0]['streams']) == 2)
            st = e.status('inputs', 'cam')
            codecs = sorted(x['codec'] for x in st['programs'][0]['streams'])
            check(codecs == ['AAC audio', 'H.264 video'], 'streams', codecs)
            f = e.path('out.ts')
            e.output('o', file_url(f), ['cam'], bitrate=6000000)
            record(e, f, 10)
            x = e.status('inputs', 'cam')
            check(x['sources'][0]['rtp_received'] > 500 and x['sources'][0]['rtp_lost'] == 0, 'RTP', x['sources'][0], 'camera:', s.trouble())
            e.close(keep=True)
            fr, bad = decode_errors(f, 6, '-ss', '1')
            check(fr > 120 and len(bad) <= 1, 'decoding', fr, bad, 'camera:', s.trouble())
        finally:
            s.close()


@case
def rtmp():
    """RTMP: a publisher, viewers, and publishing onwards; H.264 and HEVC."""
    with engine('rtmp') as e:
        p = e.system['rtmp_port']
        e.input('in', {'url': 'rtmp://0.0.0.0:%d/live/in' % p, 'listen': True})
        time.sleep(1)
        e.run(['ffmpeg', '-hide_banner', '-loglevel', 'error', '-re', '-stream_loop', '-1', '-i', os.path.join(MEDIA, 'spts.ts'), '-c', 'copy', '-bsf:a', 'aac_adtstoasc', '-f', 'flv', 'rtmp://127.0.0.1:%d/live/in' % p])
        e.wait_input('in')
        e.output('o', [{'url': 'rtmp://0.0.0.0:%d/play/out' % p, 'listen': True}, {'url': 'rtmp://127.0.0.1:%d/live/second' % p}, {'url': file_url(e.path('o.ts'))}], ['in'], bitrate=5000000)
        e.input('second', {'url': 'rtmp://0.0.0.0:%d/live/second' % p, 'listen': True})
        e.input('pull', 'rtmp://127.0.0.1:%d/play/out' % p)
        for i in ('second', 'pull'):
            e.wait('both streams of ' + i, lambda: len(e.wait_input(i, secs=30)['programs'][0]['streams']) == 2)
            st = e.status('inputs', i)
            check(sorted(x['codec'] for x in st['programs'][0]['streams']) == ['AAC audio', 'H.264 video'], i, st['programs'])
        check(probe('rtmp://127.0.0.1:%d/play/out' % p) == ['aac', 'h264'], 'FFprobe')
        fr, bad = decode_errors('rtmp://127.0.0.1:%d/play/out' % p, 6)
        check(fr > 120 and not bad, 'decoding', fr, bad)
        # HEVC in enhanced RTMP
        e.input('h', media('hevc.ts'))
        e.output('oh', {'url': 'rtmp://0.0.0.0:%d/play/h' % p, 'listen': True}, ['h'], bitrate=3000000)
        e.input('hback', 'rtmp://127.0.0.1:%d/play/h' % p)
        e.wait('both streams', lambda: len(e.wait_input('hback', secs=30)['programs'][0]['streams']) == 2)
        st = e.status('inputs', 'hback')
        check(sorted(x['codec'] for x in st['programs'][0]['streams']) == ['AAC audio', 'HEVC video'], 'HEVC', st['programs'])


@case
def hls():
    """HLS out, checked by FFmpeg, and in again."""
    with engine('hls') as e:
        e.input('a', media('spts.ts'))
        e.wait_input('a')
        os.mkdir(e.path('hls'))
        e.output('o', {'url': 'hls://alpha', 'segment_ms': 2000, 'segments': 4, 'directory': e.path('hls')}, ['a'], bitrate=4000000)
        u = 'http://127.0.0.1:%d/hls/alpha/index.m3u8' % e.system['media_port']
        e.wait('playlist', lambda: e.status('outputs', 'o')['destinations'][0]['ok'], 15)
        e.input('back', u)
        e.wait_input('back', secs=30)
        time.sleep(6)
        check(probe(u) == ['aac', 'h264'], 'FFprobe')
        fr, bad = decode_errors(u, 10)  # FFmpeg 9 leaves out the first 2 s when the playlist moves on
        check(fr > 180 and not bad, 'decoding', fr, bad)
        s = e.status('inputs', 'back')
        check(s['cc_errors'] <= 1 and s['receiving'], 'continuity', s['cc_errors'])
        files = os.listdir(e.path('hls'))
        check('index.m3u8' in files and 4 <= len([x for x in files if x.endswith('.ts')]) <= 9, 'files', files)


@case
def dash():
    """MPEG-DASH out, checked by FFmpeg, and in again; H.264 and HEVC."""
    with engine('dash') as e:
        e.input('a', media('spts.ts'))
        e.input('h', media('hevc.ts'))
        e.wait_input('a'), e.wait_input('h')
        base = 'http://127.0.0.1:%d/dash/' % e.system['media_port']
        e.output('o', {'url': 'dash://alpha', 'segment_ms': 2000, 'segments': 5}, ['a'], bitrate=4000000)
        e.output('p', {'url': 'dash://hevc', 'segment_ms': 2000, 'segments': 5}, ['h'], bitrate=4000000)
        for o in 'op':
            e.wait('manifest', lambda: e.status('outputs', o)['destinations'][0]['ok'], 15)
        # With fewer segments FFmpeg reaches the end, asks for the next one without a pause until it is there, and version 9 gives up after 100 times
        for o in ('alpha', 'hevc'):
            e.wait('segments', lambda: urllib.request.urlopen(base + o + '/manifest.mpd', timeout=5).read().split(b'</SegmentTimeline>')[0].count(b'<S ') >= 4, 15)
        fr, bad = decode_errors(base + 'alpha/manifest.mpd', 6)
        check(fr > 120 and not bad, 'decoding', fr, bad)
        e.input('back', base + 'alpha/manifest.mpd')
        e.input('hback', base + 'hevc/manifest.mpd')
        check(probe(base + 'alpha/manifest.mpd') == ['aac', 'h264'], 'FFprobe')
        check(probe(base + 'hevc/manifest.mpd') == ['aac', 'hevc'], 'FFprobe HEVC')
        for i, c in (('back', 'H.264 video'), ('hback', 'HEVC video')):
            e.wait('both streams of ' + i, lambda: len(e.wait_input(i, secs=30)['programs'][0]['streams']) == 2)
            st = e.status('inputs', i)
            check(sorted(x['codec'] for x in st['programs'][0]['streams']) == ['AAC audio', c], i, st['programs'])


KEY8, KEY8B = '1122336644556603', 'A1B2C317D4E5F6AF'
KEY16, KEY16B = '00112233445566778899AABBCCDDEEFF', '0F1E2D3C4B5A69788796A5B4C3D2E1F0'


def scramble_case(name, scr, desc, args, casys=None):
    """Scrambled by the engine, opened by TSDuck and by an input of the engine."""
    def run():
        with engine(name) as e:
            e.input('a', media('spts.ts'))
            e.wait_input('a')
            f, g, h = e.path('scr.ts'), e.path('clear.ts'), e.path('own.ts')
            e.output('o', [file_url(f), udp(e, 10)], [{'input': 'a', 'scrambling': scr}], bitrate=4000000)
            d = dict(scr)
            d.pop('crypto_period_s', None)
            e.input('back', udp(e, 10), descramble=[d])
            e.wait_input('back')
            e.output('p', file_url(h), ['back'], bitrate=5000000)
            record(e, f, 11)
            e.close(keep=True)
            ts, sv, pid = analyze(f)
            n = scrambled(f, 257)
            check(sv[101]['access'] == 'scrambled' and n[0] == 0 and n[1] > 5000, 'not scrambled', n)
            check(pid[0]['scrambled'] == '0' and pid[256]['scrambled'] == '0', 'tables are scrambled')
            pcr_ok(f, 4000000, skip=4000)
            if casys:
                o = subprocess.run(['tstables', f, '--pid', '256', '--max-tables', '1'], env=tool_env(), stdout=subprocess.PIPE).stdout.decode()
                check(casys in o, 'signalling', o)
            # TSDuck takes the keys in turn from the first period on, which may be an odd one
            first = next(x[3] >> 6 for x in packets(f) if x[3] >> 6)
            keys = [scr['even_key'], scr.get('odd_key', '')]
            open(e.path('cw'), 'w').write('\n'.join(keys[::-1 if first == 3 else 1] * 40))
            o = tsp('-I', 'file', f, '-P', 'descrambler', *[a.replace('{cw}', e.path('cw')) for a in args], '101', '-O', 'file', g)
            for x in (g, h):
                fr, bad = decode_errors(x, 6, '-ss', '1')
                check(fr > 120 and len(bad) <= 1, 'decoding of ' + os.path.basename(x), fr, bad, o)
            ts, sv, pid = analyze(h)
            check(sv[101]['access'] == 'clear' and 'CA system' not in str(sv), 'own descrambling', sv)
    run.__doc__ = desc
    run.__name__ = name
    CASES[name] = run


scramble_case('scr_csa2', {'mode': 'csa2', 'even_key': KEY8, 'odd_key': KEY8B, 'crypto_period_s': 3}, 'DVB-CSA2 with changing keys', ['--dvb-csa2', '--no-entropy-reduction', '--cw-file', '{cw}'], 'Scrambling')
scramble_case('scr_biss1', {'mode': 'biss1', 'even_key': '112233445566'}, 'BISS mode 1', ['--dvb-csa2', '--no-entropy-reduction', '--cw', '11223366445566FF'], '0x2600')
scramble_case('scr_biss2', {'mode': 'biss2', 'even_key': KEY16}, 'BISS 2 mode 1', ['--dvb-cissa', '--cw', KEY16], '0x2602')
scramble_case('scr_biss2e', {'mode': 'biss2e', 'even_key': '69c4e0d86a7b0430d8cdb78070b4c55a', 'injected_id': '000102030405060708090a0b0c0d0e0f'}, 'BISS 2 mode E, with the example of EBU Tech 3292', ['--dvb-cissa', '--cw', KEY16], '0x2602')
scramble_case('scr_cissa', {'mode': 'cissa', 'even_key': KEY16}, 'DVB-CISSA (AES-128-CBC)', ['--dvb-cissa', '--cw', KEY16], '0x10')
scramble_case('scr_aes', {'mode': 'aes-cbc', 'even_key': KEY16, 'iv': KEY16B}, 'AES-128-CBC with a chosen vector', ['--aes-cbc', '--iv', KEY16B, '--cw', KEY16])


@case
def csa3():
    """DVB-CSA3 is refused without a cipher module and works with one."""
    with engine('csa3') as e:
        e.input('a', media('spts.ts'))
        scr = {'mode': 'csa3', 'even_key': KEY16, 'odd_key': KEY16B, 'crypto_period_s': 2}
        r = e.call('POST', '/api/outputs', {'id': 'o', 'services': [{'input': 'a', 'scrambling': scr}]}, status=400)
        check('module' in r['error'], 'message', r)
        so = os.path.join(os.path.dirname(BIN), 'test_cipher.dll' if WIN else 'test_cipher.so')
        e.call('PATCH', '/api/system', {'csa3_module': so})
        e.wait_input('a')
        f, h = e.path('scr.ts'), e.path('own.ts')
        e.output('o', [file_url(f), udp(e, 10)], [{'input': 'a', 'scrambling': scr}], bitrate=4000000)
        e.input('back', udp(e, 10), descramble=[{'mode': 'csa3', 'even_key': KEY16, 'odd_key': KEY16B}])
        e.wait_input('back')
        e.output('p', file_url(h), ['back'], bitrate=5000000)
        record(e, h, 9)
        e.close(keep=True)
        check(analyze(f)[1][101]['access'] == 'scrambled', 'not scrambled')
        fr, bad = decode_errors(h, 5, '-ss', '1')
        check(fr > 100 and len(bad) <= 1, 'decoding', fr, bad)


@case
def redundancy():
    """The backup takes over with stable PIDs, and the primary comes back."""
    with engine('red') as e:
        e.input('a', udp(e, 10), udp(e, 11), loss_ms=500, revert_s=3)
        p = e.send('spts.ts', 10)
        # the backup has other PIDs and another programme number
        e.send('backup.ts', 11)
        e.wait_input('a')
        f = e.path('out.ts')
        e.output('o', file_url(f), [{'input': 'a', 'program': 101}], bitrate=4000000)
        time.sleep(4)
        t0 = time.time()
        p.kill()
        e.wait('the switch', lambda: e.status('inputs', 'a')['active_source'] == 1, 5)
        t1 = time.time() - t0
        time.sleep(4)
        e.send('spts.ts', 10)
        e.wait('the way back', lambda: e.status('inputs', 'a')['active_source'] == 0, 15)
        time.sleep(3)
        e.close(keep=True)
        ts, sv, pid = analyze(f)
        check(set(sv) == {101}, 'services', sv)
        check(257 in pid and 258 in pid and 1010 not in pid and 1011 not in pid, 'PIDs', sorted(pid))
        fr, bad = decode_errors(f, 30)
        check(fr > 300, 'frames', fr)
        return 'switched after %.1f s, %d frames' % (t1, fr)


@case
def tables():
    """Injected tables, tables from a directory, extraction, and BAT or NIT passing."""
    with engine('tables') as e:
        e.input('a', media('spts.ts'))
        e.wait_input('a')
        d = e.path('spool')
        os.mkdir(d)
        sec = bytes.fromhex('80B00D1234C10000AABBCCDD00000000')  # a wrong CRC is corrected
        f = e.path('out.ts')
        e.output('o', file_url(f), ['a'], bitrate=4000000, spool_directory=d, inject=[{'name': 'x', 'pid': 3000, 'interval_ms': 200, 'data': sec.hex()}])
        time.sleep(1)
        open(os.path.join(d, '0x0bb9_100_guide.bin'), 'wb').write(sec + sec.replace(b'\x00\x00\xAA', b'\x01\x01\xAA'))
        record(e, f, 9)
        raw = e.call('GET', '/api/inputs/a/sections?pid=0&table=0', raw=True)
        check(raw[0] == 0 and raw[3:5] == b'\x00\x01', 'extracted PAT', raw.hex())
        t = e.call('GET', '/api/inputs/a/tables')['tables']
        check({x['table'] for x in t} >= {'PAT', 'PMT', 'SDT actual'}, 'tables', t)
        e.close(keep=True)
        ts, sv, pid = analyze(f)
        n, m = int(pid[3000]['packets']), int(pid[3001]['packets'])
        secs = int(ts['packets']) * 1504 / 4000000
        check(abs(n - secs * 5) < 8 and m > (secs - 4) * 18, 'rhythm', n, m, secs)
        o = tsp('-I', 'file', f, '-P', 'tables', '--pid', '3000', '--all-sections', '--max-tables', '1', '-O', 'drop')
        check('3000' in o or '0x80' in o, 'injected section', o)


@case
def epg():
    """XMLTV to EIT present/following and schedule, and the guide of an input passed on."""
    with engine('epg') as e:
        e.input('a', media('spts.ts'))
        e.wait_input('a')
        now = int(time.time())
        ev = []
        t = now - 1800
        for i in range(60):
            ev.append('<programme channel="one.tv" start="%s +0000" stop="%s +0000"><title lang="en">Show %d &amp; more</title><desc>Déscription %s</desc><category>News</category></programme>'
                      % (time.strftime('%Y%m%d%H%M%S', time.gmtime(t)), time.strftime('%Y%m%d%H%M%S', time.gmtime(t + 3600)), i, 'long text ' * 40))
            t += 3600
        x = '<?xml version="1.0"?><tv><channel id="one.tv"><display-name>One</display-name></channel>' + ''.join(ev) + '</tv>'
        r = e.call('POST', '/api/epg/import', x.encode())
        check(r['events'] == 60, 'import', r)
        f, g = e.path('out.ts'), e.path('second.ts')
        e.output('o', [file_url(f), udp(e, 10)], [{'input': 'a', 'epg': 'channel', 'epg_channel': 'one.tv'}], bitrate=5000000, psi={'eit_schedule_days': 3, 'eit_schedule_ms': 5000})
        e.input('b', udp(e, 10))
        e.wait_input('b')
        e.output('p', file_url(g), ['b'], bitrate=5000000, psi={'eit_schedule_days': 3, 'eit_schedule_ms': 5000})
        record(e, f, 20)
        s = e.status('outputs', 'o')
        ch = [c for c in e.call('GET', '/api/epg/channels') if c['source'] == 'input' and c['input'] == 'b']
        check(ch and ch[0]['events'] > 40, 'collected events', ch)
        e.close(keep=True)
        for n in (f, g):
            o = subprocess.run(['tstables', n, '--pid', '18', '--tid', '0x4E'], env=tool_env(), stdout=subprocess.PIPE).stdout.decode().split('* EIT')[-1]  # the last one
            check('Show 0 & more' in o and 'Show 1 & more' in o and 'Déscription' in o, 'present and following of ' + n, o[:1500])
            o = subprocess.run(['tstables', n, '--pid', '18', '--tid', '0x50', '--all-sections'], env=tool_env(), stdout=subprocess.PIPE).stdout.decode()
            check('Show 20 & more' in o and 'Show 47 & more' in o, 'schedule of ' + n, o[:800])
        bad = [t for t in s['tr101290'] if t['no'].startswith('3.6') and t['count']]
        check(not bad, 'EIT errors', bad)


@case
def control():
    """Login, rights, checks of the input, hidden keys, storing and starting again."""
    with engine('control') as e:
        tok = e.token
        e.token = None
        e.call('GET', '/api/status', status=401)
        e.call('POST', '/api/login', {'user': 'admin', 'password': 'wrong'}, status=401)
        e.token = tok
        e.call('POST', '/api/inputs', {'id': 'x', 'sources': [{'url': 'nonsense'}]}, status=400)
        e.call('POST', '/api/inputs', {'id': 'x', 'sources': [{'url': 'udp://1.2.3.4:5'}], 'typo': 1}, status=400)
        e.call('POST', '/api/inputs', b'{"id": ', status=400)
        e.input('a', media('spts.ts'))
        e.output('o', udp(e, 10), [{'input': 'a', 'scrambling': {'mode': 'biss1', 'even_key': '112233445566'}}])
        e.call('DELETE', '/api/inputs/a', status=409)
        c = e.call('GET', '/api/outputs/o')
        k = c['services'][0]['scrambling']['even_key']
        check('1122' not in k and k.startswith('***'), 'the key is shown', k)
        c['name'] = 'renamed'
        e.call('PUT', '/api/outputs/o', c)
        full = json.loads(e.call('GET', '/api/config?secrets=1', raw=True))
        check(full['outputs'][0]['services'][0]['scrambling']['even_key'] == '112233445566' and full['outputs'][0]['name'] == 'renamed', 'the key is lost', full['outputs'])
        e.call('POST', '/api/users', {'name': 'eve', 'role': 'viewer', 'password': 'viewer-pass'})
        e.token = None
        e.token = e.call('POST', '/api/login', {'user': 'eve', 'password': 'viewer-pass'})['token']
        e.call('GET', '/api/status')
        e.call('PUT', '/api/outputs/o', c, status=403)
        e.call('GET', '/api/config?secrets=1', status=403)
        e.call('GET', '/api/users', status=403)
        check(e.call('GET', '/api/outputs/o')['services'][0]['scrambling']['even_key'] == '********', 'viewer sees a key')
        # the same after a new start
        e.stop()
        check_private(e.path('config.json'))
        e.start()
        s = e.call('GET', '/api/status')
        check([x['id'] for x in s['inputs']] == ['a'] and s['outputs'][0]['name'] == 'renamed', 'stored', s)
        # a whole configuration
        full['outputs'] = []
        e.call('PUT', '/api/config', full)
        check(not e.call('GET', '/api/outputs'), 'outputs remain')
        e.token = None
        for i in range(5):
            e.call('POST', '/api/login', {'user': 'admin', 'password': 'x'}, status=401)
        e.call('POST', '/api/login', {'user': 'admin', 'password': 'integration'}, status=429)


@case
def edits():
    """An output is changed again and again while it runs; the stream goes on."""
    with engine('edits') as e:
        e.input('m', media('mpts.ts'))
        e.wait_input('m', 3)
        e.output('o', udp(e, 10), [{'input': 'm', 'program': 1}], bitrate=9000000)
        e.input('b', udp(e, 10))
        e.wait_input('b')
        for i in range(12):
            sv = [{'input': 'm', 'program': 1}] + ([{'input': 'm', 'program': 2}] if i % 2 else [])
            e.call('PATCH', '/api/outputs/o', {'services': sv, 'name': 'n%d' % i})
            time.sleep(0.4)
        time.sleep(2)
        s = e.status('inputs', 'b')
        check(s['receiving'] and len(s['programs']) == 2, 'services', s['programs'])
        check(s['cc_errors'] <= 24, 'continuity errors', s['cc_errors'])
        v = [t for t in e.call('GET', '/api/inputs/b/tables')['tables'] if t['table'] == 'PAT']
        return '%d continuity errors in 12 changes, PAT version %d' % (s['cc_errors'], v[0]['version'])


# ---------------------------------------------------------------- other people's servers

def web(e, n, directory, tls=None):
    """A plain web server on a directory, in this process."""
    import functools, http.server, ssl, threading

    class Quiet(http.server.SimpleHTTPRequestHandler):
        protocol_version = 'HTTP/1.1'

        def log_message(self, *a):
            pass
    s = http.server.ThreadingHTTPServer(('127.0.0.1', e.port(n)), functools.partial(Quiet, directory=directory))
    if tls:
        c = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        c.load_cert_chain(*tls)
        s.socket = c.wrap_socket(s.socket, server_side=True)
    s.daemon_threads = True
    threading.Thread(target=s.serve_forever, daemon=True).start()
    return s


def certificate(e):
    c, k = e.path('cert.pem'), e.path('key.pem')
    cert.make(c, k)
    return c, k


FF = ['ffmpeg', '-hide_banner', '-loglevel', 'error']


@case
def foreign_abr():
    """HLS and MPEG-DASH as FFmpeg writes them: fragmented MP4, separate audio, encryption, numbers and time lines."""
    with engine('abr') as e:
        d = e.path('www')
        for n in ('fmp4', 'aes', 'dash', 'dashnum'):
            os.makedirs(os.path.join(d, n))
        src = ['-re', '-stream_loop', '-1', '-i', os.path.join(MEDIA, 'spts.mp4')]
        open(e.path('key'), 'wb').write(bytes(range(16)))
        open(os.path.join(d, 'aes', 'k.bin'), 'wb').write(bytes(range(16)))
        open(e.path('keyinfo'), 'w').write('k.bin\n%s\n' % e.path('key'))
        w = lambda n, f: os.path.join(d, n, f).replace('\\', '/')  # FFmpeg looks for the last /
        e.run(FF + src + ['-map', '0:v', '-map', '0:a', '-c', 'copy', '-f', 'hls', '-hls_time', '2', '-hls_list_size', '6', '-hls_segment_type', 'fmp4', '-hls_flags', 'delete_segments',
                          '-master_pl_name', 'master.m3u8', '-var_stream_map', 'a:0,agroup:snd,language:eng v:0,agroup:snd', w('fmp4', 's%v.m3u8')])
        e.run(FF + src + ['-c', 'copy', '-f', 'hls', '-hls_time', '2', '-hls_list_size', '6', '-hls_flags', 'delete_segments', '-hls_key_info_file', e.path('keyinfo'), w('aes', 'index.m3u8')])
        for n, t in (('dash', '1'), ('dashnum', '0')):
            e.run(FF + src + ['-map', '0', '-c', 'copy', '-f', 'dash', '-seg_duration', '2', '-use_timeline', t, '-use_template', '1', '-window_size', '6', '-extra_window_size', '6', '-remove_at_exit', '0', w(n, 'm.mpd')])
        s = web(e, 30, d)
        try:
            for f in (w('fmp4', 'master.m3u8'), w('aes', 'index.m3u8'), w('dash', 'm.mpd'), w('dashnum', 'm.mpd')):
                e.wait(f, lambda: os.path.exists(f))
            time.sleep(6)
            b = 'http://127.0.0.1:%d/' % e.port(30)
            ins = {'fmp4': 'fmp4/master.m3u8', 'aes': 'aes/index.m3u8', 'dash': 'dash/m.mpd', 'dashnum': 'dashnum/m.mpd'}
            for i, u in ins.items():
                e.input(i, b + u)
            for i in ins:
                e.wait('both streams of ' + i, lambda: len(e.wait_input(i)['programs'][0]['streams']) == 2)
                e.output('o' + i, file_url(e.path(i + '.ts')), [i], bitrate=5000000)
            time.sleep(11)
            seen = {i: e.status('inputs', i) for i in ins}
        finally:
            s.shutdown()
            s.server_close()
        e.close(keep=True)
        for i in ins:
            check(seen[i]['cc_errors'] == 0, 'continuity of ' + i, seen[i]['cc_errors'])
            cc_ok(e.path(i + '.ts'))
            fr, bad = decode_errors(e.path(i + '.ts'), 6, '-ss', '1')
            check(fr > 120 and len(bad) <= 1, 'decoding of ' + i, fr, bad)


@case
def push():
    """Publishing by RTSP and RTMP into FFmpeg as the server."""
    with engine('push') as e:
        e.input('a', media('spts.ts'))
        e.wait_input('a')
        f, g = e.path('rtsp.ts'), e.path('rtmp.flv')
        e.run(FF + ['-listen_timeout', '30', '-i', 'rtsp://127.0.0.1:%d/live/x' % e.port(20), '-c', 'copy', '-f', 'mpegts', f])
        e.run(FF + ['-listen', '1', '-i', 'rtmp://127.0.0.1:%d/live/x' % e.port(21), '-c', 'copy', '-f', 'flv', g])
        time.sleep(1)
        e.output('o', ['rtsp://127.0.0.1:%d/live/x' % e.port(20), 'rtmp://127.0.0.1:%d/live/x' % e.port(21)], ['a'], bitrate=4000000)
        e.wait('publishing', lambda: e.status('outputs', 'o')['destinations_ok'], 15)
        time.sleep(12)
        s = e.status('outputs', 'o')
        check(s['destinations_ok'], 'state', s['destinations'])
        e.close(keep=True)
        for x in (f, g):
            check(probe(x) == ['aac', 'h264'], 'streams in ' + x)
            fr, bad = decode_errors(x, 6)
            check(fr > 100 and len(bad) <= 1, 'decoding of ' + x, fr, bad)


@case
def tls():
    """HTTPS: sources with a certificate that is trusted, or not, and the administration."""
    with engine('tls') as e:
        crt = certificate(e)
        d = e.path('www')
        os.mkdir(d)
        e.run(FF + ['-re', '-stream_loop', '-1', '-i', os.path.join(MEDIA, 'spts.mp4'), '-c', 'copy', '-f', 'hls', '-hls_time', '2', '-hls_list_size', '6', '-hls_flags', 'delete_segments', os.path.join(d, 'i.m3u8')])
        s = web(e, 30, d, crt)
        try:
            e.wait('playlist', lambda: os.path.exists(os.path.join(d, 'i.m3u8')))
            u = 'https://localhost:%d/i.m3u8' % e.port(30)
            e.input('no', u)
            e.input('yes', {'url': u, 'verify_tls': False})
            e.wait_input('yes')
            x = e.status('inputs', 'no')
            check(not x['receiving'] and 'trusted' in x['sources'][0]['info'], 'an unknown certificate is accepted', x['sources'])
        finally:
            s.shutdown()
            s.server_close()
        e.call('PATCH', '/api/system', {'web_certificate': crt[0], 'web_private_key': crt[1]})
        time.sleep(2)
        import ssl
        c = ssl.create_default_context(cafile=crt[0])
        for v in (ssl.TLSVersion.TLSv1_2, ssl.TLSVersion.TLSv1_3):
            c.minimum_version = c.maximum_version = v
            with urllib.request.urlopen('https://localhost:%d/' % e.system['web_port'], context=c, timeout=10) as r:
                check(b'TS Remultiplexer' in r.read(), 'page')
