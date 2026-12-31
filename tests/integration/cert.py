"""A certificate for localhost, signed by itself (ECDSA, P-256). For the tests only: made here
because Windows has no openssl command. Not for real keys: the arithmetic is not constant in time."""
import base64, datetime, hashlib, secrets

P = 2 ** 256 - 2 ** 224 + 2 ** 192 + 2 ** 96 - 1
N = 0xFFFFFFFF00000000FFFFFFFFFFFFFFFFBCE6FAADA7179E84F3B9CAC2FC632551
G = (0x6B17D1F2E12C4247F8BCE6E563A440F277037D812DEB33A0F4A13945D898C296, 0x4FE342E2FE1A7F9B8EE7EB4A7C0F9E162BCE33576B315ECECBB6406837BF51F5)


def add(a, b):
    if a is None or b is None:
        return a or b
    if a[0] == b[0] and (a[1] + b[1]) % P == 0:
        return None
    m = (3 * a[0] * a[0] - 3) * pow(2 * a[1], -1, P) if a == b else (b[1] - a[1]) * pow(b[0] - a[0], -1, P)
    x = (m * m - a[0] - b[0]) % P
    return x, (m * (a[0] - x) - a[1]) % P


def mul(k, p):
    r = None
    while k:
        r, p, k = add(r, p) if k & 1 else r, add(p, p), k >> 1
    return r


def der(tag, *parts):
    b = b''.join(parts)
    n = len(b)
    return bytes([tag]) + (bytes([n]) if n < 128 else bytes([0x81, n]) if n < 256 else bytes([0x82, n >> 8, n & 255])) + b


def num(n):
    return der(2, n.to_bytes(n.bit_length() // 8 + 1, 'big'))


def oid(h):
    return der(6, bytes.fromhex(h))


def pem(kind, b):
    return '-----BEGIN %s-----\n%s-----END %s-----\n' % (kind, base64.encodebytes(b).decode(), kind)


def make(cert, key):
    seq, octets, bits = lambda *a: der(0x30, *a), lambda b: der(4, b), lambda b: der(3, b'\0' + b)
    d = secrets.randbelow(N - 1) + 1
    q = mul(d, G)
    point = b'\4' + q[0].to_bytes(32, 'big') + q[1].to_bytes(32, 'big')
    curve, sha = seq(oid('2A8648CE3D0201'), oid('2A8648CE3D030107')), seq(oid('2A8648CE3D040302'))
    name = seq(der(0x31, seq(oid('550403'), der(12, b'localhost'))))
    now = datetime.datetime.now(datetime.timezone.utc)
    when = lambda days: der(0x17, (now + datetime.timedelta(days)).strftime('%y%m%d%H%M%SZ').encode())
    ident, yes = hashlib.sha1(point).digest(), der(1, b'\xff')
    ext = seq(seq(oid('551D13'), yes, octets(seq(yes))),                                       # a CA, as it signs itself
              seq(oid('551D0F'), yes, octets(der(3, b'\2\x84'))),                              # signatures, certificates
              seq(oid('551D0E'), octets(octets(ident))), seq(oid('551D23'), octets(seq(der(0x80, ident)))),
              seq(oid('551D11'), octets(seq(der(0x82, b'localhost'), der(0x87, bytes([127, 0, 0, 1]))))))
    tbs = seq(der(0xA0, num(2)), num(secrets.randbits(120) | 1), sha, name, seq(when(-1), when(2)), name, seq(curve, bits(point)), der(0xA3, ext))
    k = secrets.randbelow(N - 1) + 1
    r = mul(k, G)[0] % N
    s = pow(k, -1, N) * (int.from_bytes(hashlib.sha256(tbs).digest(), 'big') + r * d) % N
    open(cert, 'w').write(pem('CERTIFICATE', seq(tbs, sha, bits(seq(num(r), num(s))))))
    open(key, 'w').write(pem('PRIVATE KEY', seq(num(0), curve, octets(seq(num(1), octets(d.to_bytes(32, 'big')), der(0xA1, bits(point)))))))
