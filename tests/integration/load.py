#!/usr/bin/env python3
"""Full size: 128 inputs into 128 outputs, all scrambled when asked. One engine plays
the network, a second one is measured. Usage: load.py [seconds] [none|csa2|cissa]"""
import sys, time
from lib import *

secs, mode = int(sys.argv[1]) if len(sys.argv) > 1 else 25, sys.argv[2] if len(sys.argv) > 2 else 'none'
N = int(os.environ.get('TSR_CHANNELS', '128'))
if not os.path.exists(os.path.join(MEDIA, 'spts.ts')):
    make_media()
a, b = Engine('gen'), Engine('dut')
P = 12000  # below the range from which the system gives out ports
try:
    a.input('f', media('spts.ts'))
    a.wait_input('f')
    cfg = a.call('GET', '/api/config')
    cfg['outputs'] = [{'id': 'g%d' % i, 'bitrate': 3200000, 'services': [{'input': 'f', 'sid': i + 1}], 'destinations': [{'url': 'udp://127.0.0.1:%d' % (P + i)}]} for i in range(N)]
    a.call('PUT', '/api/config', cfg)
    scr = {'none': {}, 'csa2': {'mode': 'csa2', 'even_key': '1122336644556603', 'odd_key': 'A1B2C317D4E5F6AF', 'crypto_period_s': 10}, 'cissa': {'mode': 'cissa', 'even_key': '00112233445566778899AABBCCDDEEFF'}}[mode]
    f = b.path('sample.ts')
    cfg = b.call('GET', '/api/config')
    cfg['inputs'] = [{'id': 'i%d' % i, 'sources': [{'url': 'udp://127.0.0.1:%d' % (P + i)}]} for i in range(N)]
    cfg['outputs'] = [{'id': 'o%d' % i, 'tsid': i + 1, 'bitrate': 4000000, 'services': [{'input': 'i%d' % i, 'scrambling': scr}],
                       'destinations': [{'url': 'udp://127.0.0.1:%d' % (P + 1000 + i)}] + ([{'url': file_url(f)}] if i == N // 2 else [])} for i in range(N)]
    b.call('PUT', '/api/config', cfg)
    try:
        b.wait('all inputs', lambda: sum(i['receiving'] for i in b.call('GET', '/api/status')['inputs']) == N, 20)
    except Fail:
        for i in b.call('GET', '/api/status')['inputs']:
            if not i['receiving']:
                print(i['id'], i['sources'])
        raise
    time.sleep(5)
    for x in range(N):
        b.call('POST', '/api/inputs/i%d/reset' % x, {}), b.call('POST', '/api/outputs/o%d/reset' % x, {})
    b.call('GET', '/api/status')
    time.sleep(secs)
    s = b.call('GET', '/api/status')
    ins, outs = s['inputs'], s['outputs']
    print('scrambling %s: %d inputs %.0f Mbit/s, %d outputs %.0f Mbit/s' % (mode, sum(i['receiving'] for i in ins), sum(i['bitrate'] for i in ins) / 1e6, sum(o['destinations_ok'] for o in outs), sum(o['bitrate'] for o in outs) / 1e6))
    print('processor %.0f %% of one core, busiest of %d workers %.1f %%, memory %.0f MB' % (s['cpu_percent'], s['workers'], s['worker_load_percent'], s['memory'] / 1048576))
    cc = sum(i['cc_errors'] for i in ins), sum(o['cc_errors'] for o in outs)
    err = sum(d.get('errors', 0) for o in outs for d in o['destinations'])
    bad = [o['id'] for o in outs if o['prio1'] or o['overflow'] or o['problem']]
    print('continuity errors: inputs %d, outputs %d; datagrams not sent: %d; outputs with errors: %s' % (cc[0], cc[1], err, bad or 'none'))
    b.stop()
    if have_tsduck():
        print('PCRs of one output within 1 us: %d' % pcr_ok(f, 4000000))
    ok = not sum(cc) and not err and not bad and len(ins) == N and all(i['receiving'] for i in ins)
finally:
    for e in (a, b):
        try:
            e.close()
        except Fail as x:
            print(x)
print('ok' if ok else 'FAILED')
sys.exit(not ok)
