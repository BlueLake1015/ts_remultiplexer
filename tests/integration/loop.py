#!/usr/bin/env python3
"""Every protocol out and in again within one engine. Needs only Python and the test
files (TSR_MEDIA), so it runs on Windows as well. Usage: loop.py [file for a recording]"""
import sys, time
from lib import *

keep = sys.argv[1] if len(sys.argv) > 1 else None
e = Engine('loop')
bad = []
try:
    h, p = '127.0.0.1', e.port
    s = e.system
    e.input('spts', media('spts.ts'))
    e.input('mpts', media('mpts.ts'))
    e.wait_input('spts'), e.wait_input('mpts', 3)
    out = e.path('out.ts')
    csa = {'mode': 'csa2', 'even_key': '1122336644556603', 'odd_key': 'A1B2C317D4E5F6AF', 'crypto_period_s': 2}
    biss = {'mode': 'biss2', 'even_key': '00112233445566778899AABBCCDDEEFF'}
    e.output('mux', [{'url': 'udp://%s:%d' % (h, p(10))}, {'url': 'rtp://%s:%d' % (h, p(12)), 'packet_size': 204}, {'url': 'udp://239.255.77.%d:%d' % (p(0) // 100 % 250 + 1, p(14)), 'ttl': 1, 'interface': h},
                     {'url': file_url(out)}], ['spts', {'input': 'mpts', 'program': 1}, {'input': 'mpts', 'program': 2}], bitrate=12000000)
    e.output('live', [{'url': 'rtsp://:%d/a' % s['rtsp_port'], 'listen': True}, {'url': 'rtmp://0.0.0.0:%d/x/a' % s['rtmp_port'], 'listen': True}, {'url': 'hls://a', 'segment_ms': 2000}, {'url': 'dash://a', 'segment_ms': 2000}], ['spts'], bitrate=4000000)
    e.output('csa', 'udp://%s:%d' % (h, p(16)), [{'input': 'spts', 'scrambling': csa}], bitrate=4000000)
    e.output('biss', 'udp://%s:%d' % (h, p(18)), [{'input': 'spts', 'scrambling': biss}], rate_mode='vbr', bitrate=0)
    e.wait('segments', lambda: e.status('outputs', 'live')['destinations_ok'], 20)
    web = 'http://%s:%d' % (h, s['media_port'])
    clear = lambda d: {k: v for k, v in d.items() if k != 'crypto_period_s'}
    want = {
        'udp': ('udp://:%d' % p(10), 3, {}), 'rtp204': ('rtp://:%d' % p(12), 3, {}),
        'multicast': ({'url': 'udp://239.255.77.%d:%d' % (p(0) // 100 % 250 + 1, p(14)), 'interface': h}, 3, {}),
        'rtsp-tcp': ({'url': 'rtsp://%s:%d/a' % (h, s['rtsp_port']), 'transport': 'tcp'}, 1, {}), 'rtsp-udp': ({'url': 'rtsp://%s:%d/a' % (h, s['rtsp_port']), 'transport': 'udp'}, 1, {}),
        'rtmp': ('rtmp://%s:%d/x/a' % (h, s['rtmp_port']), 1, {}), 'hls': (web + '/hls/a/index.m3u8', 1, {}), 'dash': (web + '/dash/a/manifest.mpd', 1, {}),
        'csa2': ('udp://:%d' % p(16), 1, {'descramble': [clear(csa)]}), 'biss2': ('udp://:%d' % p(18), 1, {'descramble': [biss]})}
    for i, (u, n, kw) in want.items():
        e.input(i, u, **kw)
    for i, (u, n, kw) in want.items():
        try:
            e.wait_input(i, n, 30)
        except Fail as x:
            bad.append(str(x)[:300])
    time.sleep(3)
    for i in want:
        e.call('POST', '/api/inputs/%s/reset' % i, {})
    e.output('clear', 'udp://%s:%d' % (h, p(20)), ['csa2', {'input': 'biss2', 'sid': 2}], bitrate=8000000)  # opened again: remultiplexed in the clear
    time.sleep(12)
    for i, (u, n, kw) in want.items():
        x = e.status('inputs', i)
        ok = x['receiving'] and len(x['programs']) == n and x['cc_errors'] == 0 and all(len(g['streams']) == 2 for g in x['programs'])
        print('%-9s %-3s %5.2f Mbit/s, %d services, %d continuity errors, %s' % (i, 'ok' if ok else 'BAD', x['bitrate'] / 1e6, len(x['programs']), x['cc_errors'], x['sources'][0]['info']))
        if not ok:
            bad.append(i)
    x = e.call('GET', '/api/status')
    for o in x['outputs']:
        if o['prio1'] or o['cc_errors'] or not o['destinations_ok'] or o['overflow']:
            bad.append('output %s: %s' % (o['id'], {k: o[k] for k in ('prio1', 'cc_errors', 'destinations_ok', 'overflow', 'problem')}))
    t = {t['no']: t for t in e.status('outputs', 'mux')['tr101290']}
    print('PCR accuracy errors of the output: %d' % t['2.4']['count'])
    e.stop()
    if keep:
        shutil.copyfile(out, keep)
finally:
    try:
        e.close()
    except Fail as x:
        bad.append(str(x))
print('ok' if not bad else 'FAILED: %s' % bad)
sys.exit(bool(bad))
