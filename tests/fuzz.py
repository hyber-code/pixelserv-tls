import socket, random, time, sys
random.seed(7)
def send(payload, port=18080, wait=0.05):
    try:
        s = socket.create_connection(("127.0.0.1", port), timeout=2)
        s.sendall(payload); time.sleep(wait)
        try: s.recv(4096)
        except Exception: pass
        s.close()
    except Exception as e:
        return str(e)
cases = [
 b"GET / HTTP/1.1\r\n\r\n", b"\r\n\r\n", b"", b"\x00"*4096,
 b"GET /" + b"A"*70000 + b" HTTP/1.1\r\nHost: x\r\n\r\n",
 b"GET / HTTP/1.1\r\nHost: " + b"h"*5000 + b"\r\n\r\n",
 b"GET / HTTP/1.1\r\nOrigin: " + b"o"*5000 + b"\r\nHost: a\r\n\r\n",
 b"GET / HTTP/1.1\r\nOrigin: null\r\n\r\n",
 b"POST / HTTP/1.1\r\nHost: a\r\nContent-Length: -1\r\n\r\nabc",
 b"POST / HTTP/1.1\r\nHost: a\r\nContent-Length: 99999999999\r\n\r\nabc",
 b"POST / HTTP/1.1\r\nHost: a\r\nContent-Length: abc\r\n\r\n",
 b"OPTIONS * HTTP/1.1\r\nHost: a\r\n\r\n", b"GET /log=99999999999 HTTP/1.1\r\n\r\n",
 b"GET ? HTTP/1.1\r\nHost: a\r\n\r\n", b"GET = HTTP/1.1\r\n\r\n", b"GET ;;; HTTP/1.1\r\n\r\n", b"GET #x HTTP/1.1\r\n\r\n",
 b"GET / HTTP/1.1\r\n:\r\nHost: a\r\n\r\n", b"GET /?u=http://x.com/a.gif HTTP/1.1\r\n:\r\n\r\n", b"GET\r\n\r\n", b"GET /a.gif\r\n\r\n",
 b"GET /servstats HTTP/1.1\r\nHost: a\r\n\r\n", b"GET /servstats.txt HTTP/1.1\r\n\r\n",
 b"GET /ca.crt HTTP/1.1\r\nHost: a\r\n\r\n", b"GET / \r\n", b"G", b" ",
]
for i in range(300):
    cases.append(bytes(random.getrandbits(8) for _ in range(random.randint(1, 3000))))
    cases.append(b"GET /" + bytes(random.choice(b"abc%/.?=&\r\n :") for _ in range(random.randint(1,500))) + b" HTTP/1.1\r\nHost: t\r\n\r\n")
for c in cases: send(c)
print("sent", len(cases), "cases")

# ---- TLS level: malformed ClientHello messages, in particular the server_name extension
import struct
def client_hello(sni_ext=None, extra_ext=b"", version=b"\x03\x03"):
    exts = b""
    if sni_ext is not None:
        exts += struct.pack("!HH", 0, len(sni_ext)) + sni_ext
    exts += extra_ext
    body = version + bytes(32) + b"\x00" + struct.pack("!H", 4) + b"\xc0\x2b\xc0\x2f" + b"\x01\x00"
    body += struct.pack("!H", len(exts)) + exts
    hs = b"\x01" + struct.pack("!I", len(body))[1:] + body
    return b"\x16\x03\x01" + struct.pack("!H", len(hs)) + hs
def sni(name, lst_extra=0, name_extra=0, ntype=0):
    entry = bytes([ntype]) + struct.pack("!H", len(name) + name_extra) + name
    return struct.pack("!H", len(entry) + lst_extra) + entry
tls = [
    client_hello(sni(b"example.com")),
    client_hello(sni(b"example.com", lst_extra=5)),          # list longer than the data
    client_hello(sni(b"example.com", lst_extra=-3)),        # list shorter
    client_hello(sni(b"example.com", name_extra=40)),       # name longer than the data
    client_hello(sni(b"example.com", name_extra=-5)),
    client_hello(sni(b"")),                                  # empty name
    client_hello(sni(b"a" * 5000)),
    client_hello(sni(b"../../etc/passwd")), client_hello(sni(b"a/b.c")), client_hello(sni(b"a\x00b.com")),
    client_hello(sni(b"\xff\xfe.com")), client_hello(sni(b"A.B.C.D.E.F.COM")), client_hello(sni(b"1.2.3.4")),
    client_hello(sni(b"example.com", ntype=7)),             # not a host_name
    client_hello(b"\x00"), client_hello(b"\x00\x01"), client_hello(b"\x00\x02\x00"), client_hello(b""),
    client_hello(None), client_hello(None, version=b"\x03\x01"), client_hello(None, version=b"\x02\x00"),
    b"\x16\x03\x01\x00\x05\x01\x00\x00\x01", b"\x16\x03\x03\xff\xff" + bytes(100), b"\x16\x03\x01\x00",
    b"\x80\x2e\x01\x03\x01" + bytes(60),                  # SSLv2 style hello
    b"GET / HTTP/1.1\r\nHost: x\r\n\r\n",                   # plain HTTP to the TLS port
]
for i in range(150):
    tls.append(bytes(random.getrandbits(8) for _ in range(random.randint(1, 600))))
    h = bytearray(client_hello(sni(b"fuzz.example.com")))
    for _ in range(random.randint(1, 6)):
        h[random.randrange(len(h))] = random.getrandbits(8)
    tls.append(bytes(h))
for c in tls: send(c, port=18443, wait=0.02)
print("sent", len(tls), "TLS cases")
