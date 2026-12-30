#!/usr/bin/env python3
"""Integration tests. Usage: run.py [-j N] [-k] [name ...]
TSDUCK=/dir/usr points at an unpacked TSDuck package when it is not installed."""
import argparse, concurrent.futures, sys, time, traceback
import lib
from cases import CASES

ap = argparse.ArgumentParser()
ap.add_argument('-j', type=int, default=6)
ap.add_argument('-l', action='store_true', help='list the tests')
ap.add_argument('names', nargs='*')
a = ap.parse_args()
if a.l:
    print('\n'.join('%-18s %s' % (n, (f.__doc__ or '').strip().splitlines()[0]) for n, f in CASES.items()))
    sys.exit(0)
bad = [n for n in a.names if n not in CASES]
if bad:
    sys.exit('no such test: ' + ', '.join(bad))
if not lib.have_tsduck():
    sys.exit('TSDuck (tsp) is needed')
lib.make_media()


def one(name):
    t = time.time()
    try:
        r = CASES[name]()
        return name, 'ok', time.time() - t, r or ''
    except lib.Fail as e:
        return name, 'FAILED', time.time() - t, ' '.join(str(x) for x in e.args) + (' / %r' % e.__cause__ if e.__cause__ else '')
    except Exception:
        return name, 'FAILED', time.time() - t, traceback.format_exc()


todo = a.names or list(CASES)
failed = 0
with concurrent.futures.ThreadPoolExecutor(a.j) as ex:
    for f in concurrent.futures.as_completed([ex.submit(one, n) for n in todo]):
        n, s, t, r = f.result()
        failed += s != 'ok'
        print('%-7s %-18s %5.1f s  %s' % (s, n, t, r), flush=True)
print('%d of %d passed' % (len(todo) - failed, len(todo)))
sys.exit(1 if failed else 0)
