#!/bin/bash
# Regression tests for the behaviour that matters most. Needs curl, openssl, python3, root.
# usage: tests/regress.sh ./pixelserv-tls      (build with -fsanitize=address,undefined for best results)
# Uses ports 18080 (HTTP), 18443 (HTTPS), 18444 (admin), 18081/18445 (second instance).
BIN=$(readlink -f "$1")
export NO_PROXY='*' no_proxy='*' ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=0} UBSAN_OPTIONS=print_stacktrace=1
D=$(mktemp -d); PEM=$D/pem; mkdir -p $PEM
openssl req -x509 -newkey rsa:2048 -nodes -keyout $PEM/ca.key -out $PEM/ca.crt -subj "/CN=test-ca" -days 30 2>/dev/null
chmod -R a+rwX $D
PASS=0; FAIL=0
ok()  { PASS=$((PASS+1)); echo "ok   - $1"; }
bad() { FAIL=$((FAIL+1)); echo "FAIL - $1"; }
check() { # check "name" expected actual
  if [ "$2" = "$3" ]; then ok "$1"; else bad "$1 (want '$2', got '$3')"; fi; }
has()   { # has "name" needle haystack
  case "$3" in *"$2"*) ok "$1";; *) bad "$1 (no '$2' in '${3:0:200}')";; esac; }
hasnt() { case "$3" in *"$2"*) bad "$1 (found '$2')";; *) ok "$1";; esac; }

start() { # start extra args...
  $BIN -f -u root -p 18080 -k 18443 -A 18444 -z $PEM -l 2 "$@" >>$D/log 2>&1 &
  PID=$!
  for i in $(seq 1 50); do curl -s -o /dev/null http://127.0.0.1:18080/generate_204 && return; sleep 0.1; done
}
term() { kill $1 2>/dev/null; wait $1 2>/dev/null; }
stop() { term $PID; }
http()  { curl -s --noproxy '*' "$@"; }
https() { local h=$1; shift; curl -s --noproxy '*' --cacert $PEM/ca.crt --resolve "$h:18443:127.0.0.1" "$@" "https://$h:18443/"; }
admin() { curl -sk --noproxy '*' "https://127.0.0.1:18444$1"; }
metric() { admin /metrics | awk -v m="$1" '$1==m {print $2}'; }

start

echo "== TLS"
check "first HTTPS request for a new host works" "200" "$(https ads.example.com -o /dev/null -w '%{http_code}' -X GET)"
check "certificate verifies against the CA" "0" "$(https ads.example.com -o /dev/null -w '%{ssl_verify_result}')"
check "TLS 1.2" "200" "$(https ads.example.com --tlsv1.2 --tls-max 1.2 -o /dev/null -w '%{http_code}')"
check "TLS 1.3" "200" "$(https ads.example.com --tlsv1.3 -o /dev/null -w '%{http_code}')"
check "wildcard certificate shared by sibling hosts" "200" "$(https a.b.example.org -o /dev/null -w '%{http_code}')"
check "second sibling host reuses it" "200" "$(https c.b.example.org -o /dev/null -w '%{http_code}')"
[ -f $PEM/_.b.example.org ] && ok "wildcard file _.b.example.org exists" || bad "wildcard file missing"
check "only one file for the siblings" "1" "$(ls $PEM | grep -c 'b.example.org')"
check "mixed-case SNI shares the lower-case certificate" "200" "$(https ADS.Example.COM -o /dev/null -w '%{http_code}')"
LEAF=$PEM/_.example.com   # ads.example.com has three labels: it shares the wildcard certificate of example.com
check "no duplicate for mixed case" "1" "$(ls $PEM | grep -ci '^_.example.com$')"
check "leaf files are private (0600)" "600" "$(stat -c %a $LEAF)"
openssl x509 -in $LEAF -noout -text > $D/cert.txt
has "SAN is the wildcard" "DNS:*.example.com" "$(cat $D/cert.txt)"
has "CA:FALSE" "CA:FALSE" "$(cat $D/cert.txt)"
has "digitalSignature" "Digital Signature" "$(cat $D/cert.txt)"
has "serverAuth" "TLS Web Server Authentication" "$(cat $D/cert.txt)"
has "ECDSA leaf" "id-ecPublicKey" "$(cat $D/cert.txt)"
NB=$(openssl x509 -in $LEAF -noout -startdate | cut -d= -f2)
[ $(( $(date +%s) - $(date -d "$NB" +%s) )) -gt 80000 ] && ok "notBefore is back-dated for clock skew" || bad "notBefore not back-dated"
echo | openssl s_client -connect 127.0.0.1:18443 -CAfile $PEM/ca.crt > $D/nosni.txt 2>&1
has "connecting by IP without SNI gets a certificate" "Verification: OK" "$(cat $D/nosni.txt)"
ls $PEM | grep -q '^127.0.0.1$' && ok "IP certificate file" || bad "IP certificate file"
has "IP SAN" "IP Address:127.0.0.1" "$(openssl x509 -in $PEM/127.0.0.1 -noout -text)"

echo "== SNI hardening"
mkdir -p $PEM/sub
for sni in 'sub/evil.x' '../zz' 'a..b.com' '.lead.com' 'trail.com.' 'sp ace.com' 'a,b.com' '-x.com' '_x.com' 'a;b.com'; do
  echo | openssl s_client -connect 127.0.0.1:18443 -servername "$sni" >/dev/null 2>&1
done
sleep 0.5
check "no file created through a slash in SNI" "0" "$(ls $PEM/sub | wc -l)"
check "no file escaped the folder" "0" "$(ls $D | grep -c 'zz')"
check "invalid names created nothing" "0" "$(ls -A $PEM | grep -cE 'evil|zz|a\.\.b|lead|trail|space|a,b|^-x|^_x|a;b')"
check "server still answers" "204" "$(http -o /dev/null -w '%{http_code}' http://127.0.0.1:18080/generate_204)"
LONG=$(python3 -c "print('a'*70+'.com')")
echo | openssl s_client -connect 127.0.0.1:18443 -servername "$LONG" >/dev/null 2>&1
check "label longer than 63 rejected" "0" "$(ls $PEM | grep -c '^aaaaaaaa')"
LONG2=$(python3 -c "print('.'.join(['abcdefghi']*30)+'.com')")
echo | openssl s_client -connect 127.0.0.1:18443 -servername "$LONG2" >/dev/null 2>&1
check "name longer than 253 rejected" "0" "$(ls $PEM | grep -c '^abcdefghi.abcdefghi')"
# the folder's own files must never be treated as a site certificate (2.6.7 deleted ca.key this way)
printf 'keep\n' > $PEM/oui.txt; printf '# keep\n' > $PEM/clients.ignore; : > $PEM/prefetch; chmod a+rw $PEM/oui.txt $PEM/clients.ignore $PEM/prefetch
RES="ca.key ca.crt stats.dat clients.dat clients.ignore domains.list prefetch oui.txt"
BEFORE=$(cd $PEM && for f in $RES; do [ -e $f ] && sha256sum $f; done)
for sni in $RES CA.KEY Ca.Crt prefetch.tmp stats.dat.tmp; do
  echo | openssl s_client -connect 127.0.0.1:18443 -servername "$sni" >/dev/null 2>&1
done
sleep 0.5
check "reserved names: files untouched" "$BEFORE" "$(cd $PEM && for f in $RES; do [ -e $f ] && sha256sum $f; done)"
check "reserved names: nothing created" "0" "$(ls -A $PEM | grep -ciE '^(prefetch\.tmp|stats\.dat\.tmp|_\.dat\.tmp)$')"
has "reserved names: CA still signs" "Verification: OK" "$(echo | openssl s_client -connect 127.0.0.1:18443 -servername after-reserved.example.org -CAfile $PEM/ca.crt 2>&1)"
check "server still answers after reserved names" "204" "$(http -o /dev/null -w '%{http_code}' http://127.0.0.1:18080/generate_204)"
# name that is long but legal
OKLONG=$(python3 -c "print('.'.join(['h'*60]*3)+'.example.net')")
check "long legal host works" "200" "$(https $OKLONG -o /dev/null -w '%{http_code}')"

echo "== old TLS and handshake outcomes"
OLD=$(echo | openssl s_client -connect 127.0.0.1:18443 -servername old.example.com -tls1_1 -cipher 'DEFAULT:@SECLEVEL=0' 2>&1)
sleep 0.3
case "$OLD" in
  *nknown\ option*|*"no protocols"*|*"unsupported protocol"*) echo "skip - this openssl cannot offer TLS 1.1";;
  *) [ "$(metric pixelserv_rtl_total)" -ge 1 ] && ok "refused TLS 1.1 handshake is counted (rtl)" || bad "rtl not counted: $(metric pixelserv_rtl_total)";;
esac
curl -s --noproxy '*' -o /dev/null --cacert $D/none --resolve unk.example.com:18443:127.0.0.1 https://unk.example.com:18443/ 2>/dev/null
sleep 0.3
[ "$(metric pixelserv_uca_total)" -ge 1 ] || [ "$(metric pixelserv_ucb_total)" -ge 1 ] || [ "$(metric pixelserv_uce_total)" -ge 1 ] || [ "$(metric pixelserv_slu_total)" -ge 1 ] && ok "failed client handshake is counted" || bad "no handshake failure counted"

echo "== accept loop is never blocked by slow clients"
for i in 1 2 3 4 5 6; do (sleep 4 | nc 127.0.0.1 18443 >/dev/null 2>&1 &); done
sleep 0.3
T=$(curl -s --noproxy '*' -o /dev/null -w '%{time_total}' http://127.0.0.1:18080/x.gif)
python3 -c "import sys; sys.exit(0 if float('$T') < 0.5 else 1)" && ok "HTTP latency with idle TLS connections: ${T}s" || bad "HTTP latency with idle TLS connections: ${T}s"
T=$(https quick.example.com -o /dev/null -w '%{time_total}')
python3 -c "import sys; sys.exit(0 if float('$T') < 1.5 else 1)" && ok "new HTTPS host while others are stalled: ${T}s" || bad "HTTPS slow: ${T}s"
sleep 4.5

echo "== HTTP behaviour"
check "HEAD answers 200" "200" "$(http -I -o /dev/null -w '%{http_code}' http://127.0.0.1:18080/x.gif)"
check "gif" "image/gif" "$(http -o /dev/null -w '%{content_type}' http://127.0.0.1:18080/a.gif)"
check "png" "image/png" "$(http -o /dev/null -w '%{content_type}' http://127.0.0.1:18080/a.png)"
check "jpg" "image/jpeg" "$(http -o /dev/null -w '%{content_type}' http://127.0.0.1:18080/a.jpg)"
check "webp" "image/webp" "$(http -o $D/p.webp -w '%{content_type}' http://127.0.0.1:18080/a.webp)"
check "webp is 34 bytes" "34" "$(stat -c %s $D/p.webp)"
check "svg" "image/svg+xml" "$(http -o $D/p.svg -w '%{content_type}' http://127.0.0.1:18080/a.SVG)"
check "svg length matches header" "62" "$(stat -c %s $D/p.svg)"
check "css" "text/css; charset=UTF-8" "$(http -o /dev/null -w '%{content_type}' http://127.0.0.1:18080/a.css)"
check "json is {}" "{}" "$(http http://127.0.0.1:18080/a.json)"
check "js type" "application/javascript; charset=UTF-8" "$(http -o /dev/null -w '%{content_type}' http://127.0.0.1:18080/a.js?x=1)"
check "no extension" "200" "$(http -o /dev/null -w '%{http_code}' http://127.0.0.1:18080/nothing)"
check "generate_204" "204" "$(http -o /dev/null -w '%{http_code}' http://127.0.0.1:18080/generate_204)"
check "Apple connectivity check" "<HTML><HEAD><TITLE>Success</TITLE></HEAD><BODY>Success</BODY></HTML>" "$(http http://127.0.0.1:18080/hotspot-detect.html)"
check "Microsoft connectivity check" "Microsoft Connect Test" "$(http http://127.0.0.1:18080/connecttest.txt)"
check "OPTIONS" "GET,OPTIONS" "$(http -X OPTIONS http://127.0.0.1:18080/)"
check "POST" "200" "$(http -X POST --data-binary @/etc/hostname -o /dev/null -w '%{http_code}' http://127.0.0.1:18080/p)"
check "CORS origin is reflected" "https://site.example" "$(http -D - -o /dev/null -H 'Origin: https://site.example' http://127.0.0.1:18080/x.js | tr -d '\r' | awk -F': ' 'tolower($1)=="access-control-allow-origin"{print $2}')"
STALE=$(python3 - <<'PY'
import socket, time
s = socket.create_connection(("127.0.0.1", 18080))
s.sendall(b"GET /a.dat HTTP/1.1\r\nHost: x\r\nOrigin: https://one.example\r\n\r\n"); time.sleep(0.2); s.recv(4096)
s.sendall(b"GET /b.dat HTTP/1.1\r\nHost: x\r\n\r\n"); time.sleep(0.2)
print("one.example" in s.recv(4096).decode())
PY
)
check "an Origin is not carried over to the next request on the same connection" "False" "$STALE"
check "lower-case header names are understood" "https://low.example" "$(printf 'GET /x.js HTTP/1.1\r\nhost: x\r\norigin: https://low.example\r\n\r\n' | timeout 1 nc 127.0.0.1 18080 | tr -d '\r' | awk -F': ' 'tolower($1)=="access-control-allow-origin"{print $2}')"
check "/ca.crt is served" "-----BEGIN CERTIFICATE-----" "$(http http://127.0.0.1:18080/ca.crt | head -1)"
P=$(printf 'GET /ca.crtX HTTP/1.1\r\nHost: x\r\n\r\n' | timeout 1 nc 127.0.0.1 18080)
hasnt "/ca.crtX does not return the certificate" "BEGIN CERTIFICATE" "$P"
mv $PEM/ca.crt $D/ca.crt.away
P=$(printf 'GET /ca.crt HTTP/1.1\r\nHost: x\r\n\r\n' | timeout 1 nc 127.0.0.1 18080)
mv $D/ca.crt.away $PEM/ca.crt
has "404 when the CA file is missing" "404 Not Found" "$P"
check "404 body is exactly its Content-Length" "15" "$(printf '%s' "$P" | python3 -c "import sys; d=sys.stdin.buffer.read(); print(len(d.split(b'\r\n\r\n',1)[1]))")"

echo "== administration"
has "stats page on the admin port" "pixelserv-tls statistics" "$(admin /servstats)"
has "text stats keep their format" "uts," "$(admin /servstats.txt)"
has "metrics" "pixelserv_count_total" "$(admin /metrics)"
check "stats not served on the plain HTTP port when -A is set" "200" "$(http -o $D/x -w '%{http_code}' http://127.0.0.1:18080/servstats)"
hasnt "(it is just the empty reply)" "statistics" "$(cat $D/x)"
H=$(curl -sk -D - -o /dev/null https://127.0.0.1:18444/servstats | tr -d '\r')
has "CSP header on the stats page" "Content-Security-Policy:" "$H"
has "nosniff" "X-Content-Type-Options: nosniff" "$H"
has "frame protection" "X-Frame-Options: DENY" "$H"
has "no-store" "Cache-Control: no-store" "$H"
TOKEN="reset=$(admin /servstats | grep -o "data-t='[0-9a-f]*'" | head -1 | grep -o '[0-9a-f]\{32\}')"
check "token is 32 hex digits" "38" "${#TOKEN}"
check "reset with a wrong token does nothing" "0" "$(admin '/servstats?reset=00000000000000000000000000000000' >/dev/null; [ "$(metric pixelserv_count_total)" -gt 0 ] && echo 0 || echo 1)"
curl -sk -o /dev/null "https://127.0.0.1:18444/servstats?$TOKEN"
sleep 0.3
[ "$(metric pixelserv_count_total)" -le 3 ] && ok "reset with the right token zeroes the counters" || bad "reset failed: $(metric pixelserv_count_total)"
loglevel() { admin /servstats.txt | tr ',' '\n' | awk '$2=="log" {print $1}'; }
K=${TOKEN#reset=}
admin /log=5 >/dev/null; sleep 0.2
check "/log= without the key does not change the log level" "2" "$(loglevel)"
admin "/log=5&k=00000000000000000000000000000000" >/dev/null; sleep 0.2
check "/log= with a wrong key does not change it" "2" "$(loglevel)"
check "/log= with the key is answered with a redirect" "303" "$(curl -sk -o /dev/null -w '%{http_code}' "https://127.0.0.1:18444/log=4&k=$K")"
sleep 0.2
check "/log= with the key changes it" "4" "$(loglevel)"
has "page has the log level picker" "<select id=lv>" "$(admin /servstats)"
admin "/log=2&k=$K" >/dev/null; sleep 0.2

echo "== cache survives SIGUSR1 (it used to be re-sorted by use count)"
https cache1.example.net -o /dev/null; https cache2.example.net -o /dev/null
H0=$(metric pixelserv_cert_cache_hits_total)
kill -USR1 $PID; sleep 0.5
https cache1.example.net -o /dev/null; https cache2.example.net -o /dev/null
H1=$(metric pixelserv_cert_cache_hits_total)
[ $((H1 - H0)) -ge 2 ] && ok "both certificates are still found in the cache after SIGUSR1" || bad "cache hits grew by $((H1-H0))"
[ -s $PEM/prefetch ] && ok "prefetch list written" || bad "no prefetch file"

echo "== statistics persistence"
http -o /dev/null http://127.0.0.1:18080/q.gif; http -o /dev/null http://127.0.0.1:18080/q.gif
sleep 0.3
C0=$(metric pixelserv_count_total)
SINCE0=$(admin /servstats | grep -o "counting since [0-9A-Za-z ]*" | head -1)
stop
grep -q '^count ' $PEM/stats.dat && ok "stats.dat written at shutdown (SIGTERM)" || bad "no stats.dat"
start
C1=$(metric pixelserv_count_total); A1=$(metric pixelserv_avg)
SINCE1=$(admin /servstats | grep -o "counting since [0-9A-Za-z ]*" | head -1)
[ -n "$SINCE0" ] && check "the \"counting since\" date survives a restart" "$SINCE0" "$SINCE1" || bad "no counting-since date on the page"
[ "$C1" -ge "$C0" ] && [ "$C1" -lt $((C0 + 20)) ] && ok "request counter restored ($C0 -> $C1)" || bad "request counter: $C0 -> $C1"
# after 500 requests the moving average used to restart from zero
python3 - <<'PY'
import socket
for i in range(600):
    s = socket.create_connection(("127.0.0.1", 18080)); s.sendall(b"GET /fill.gif HTTP/1.1\r\nHost: fill.example\r\n\r\n"); s.recv(200); s.close()
PY
sleep 0.5
A0=$(metric pixelserv_avg); stop; start
A1=$(metric pixelserv_avg)
[ "$A0" -gt 20 ] && [ "$A1" -ge $((A0 - A0/5)) ] && ok "average request size survives a restart with more than 500 requests ($A0 -> $A1)" || bad "average after restart: $A0 -> $A1"

echo "== recovery and safety"
stop
head -c 100 $LEAF > $LEAF.cut; mv $LEAF.cut $LEAF
touch $PEM/.tmp.stale
start
check "stale temporary files are removed at start" "0" "$(ls -A $PEM | grep -c '^.tmp')"
check "a damaged certificate file is replaced" "200" "$(https ads.example.com -o /dev/null -w '%{http_code}')"
check "and it verifies" "0" "$(https ads.example.com -o /dev/null -w '%{ssl_verify_result}')"
chmod 644 $LEAF; stop; start
check "old world-readable key files are fixed at start" "600" "$(stat -c %a $LEAF)"

echo "== limits"
stop
rm -f $PEM/*.example.* $PEM/_.* $PEM/127.0.0.1 $PEM/prefetch $PEM/sub -r 2>/dev/null
mkdir -p $PEM
start -C 3
for h in l1.org l2.org l3.org l4.org l5.org; do https $h -o /dev/null; done
check "certificate files stop at the limit" "3" "$(ls $PEM | grep -c '\.org$')"
[ "$(metric pixelserv_cert_files)" = "4" ] && ok "metric counts the 3 hosts plus the exempt certificate of the server address" || bad "metric: $(metric pixelserv_cert_files)"
has "page warns about the limit" "certificate limit" "$(admin /servstats)"
stop

echo "== one client cannot take every connection (-M)"
start -M 2
CLT0=$(admin /servstats.txt | tr ',' '\n' | awk '$2=="clt" {print $1}')
python3 - <<'PY' > $D/m.txt
import socket, time
held = [socket.create_connection(("127.0.0.1", 18080)) for _ in range(2)]
time.sleep(0.3)
third = socket.create_connection(("127.0.0.1", 18080))
third.settimeout(2)
try:
    print("closed" if third.recv(1) == b"" else "open")
except socket.timeout:
    print("open")
except ConnectionResetError:
    print("closed")
for s in held: s.close()
PY
check "third connection from the same address is refused" "closed" "$(cat $D/m.txt)"
sleep 0.3
check "refusal is counted (clt)" "$((CLT0 + 1))" "$(admin /servstats.txt | tr ',' '\n' | awk '$2=="clt" {print $1}')"
check "after the others close, the address is served again" "204" "$(http -o /dev/null -w '%{http_code}' http://127.0.0.1:18080/generate_204)"
stop

echo "== configuration errors"
cp $PEM/ca.key $D/ca.key.good
openssl genrsa -out $PEM/ca.key 2048 2>/dev/null
$BIN -f -u root -p 18080 -k 18443 -z $PEM -l 2 >$D/mismatch.log 2>&1; check "CA key that does not match ca.crt: exit status 1" "1" "$?"
cp $D/ca.key.good $PEM/ca.key
$BIN -f -u nosuchuser_xyz -p 18080 -k 18443 -z $PEM -l 2 >$D/nouser.log 2>&1; check "unknown -u user: exit status 1" "1" "$?"
$BIN -f -p 99999 >/dev/null 2>&1; check "bad port number: exit status 1" "1" "$?"

echo "== redirect (-R) cannot inject headers"
$BIN -f -u root -p 18081 -k 18445 -z $PEM -l 2 -R >$D/r.log 2>&1 &
RPID=$!; sleep 1
R=$(printf 'GET /ad?u=http://x.example/a%%250d%%250aSet-Cookie:%%2520evil=1 HTTP/1.1\r\nHost: x\r\n\r\n' | timeout 1 nc 127.0.0.1 18081 | tr -d '\r')
hasnt "no injected header" "Set-Cookie" "$R"
R=$(printf 'GET /ad?u=http://x.example/ok.html HTTP/1.1\r\nHost: x\r\n\r\n' | timeout 1 nc 127.0.0.1 18081 | tr -d '\r')
has "ordinary redirect still works" "Location: http://x.example/ok.html" "$R"
term $RPID

echo "== IPv6"
if grep -q 00000000000000000000000000000001 /proc/net/if_inet6 2>/dev/null; then
  start
  check "HTTP over IPv6" "204" "$(curl -g -s --noproxy '*' -o /dev/null -w '%{http_code}' 'http://[::1]:18080/generate_204')"
  check "HTTPS over IPv6" "200" "$(curl -g -s --noproxy '*' --cacert $PEM/ca.crt --resolve v6.example.com:18443:::1 -o /dev/null -w '%{http_code}' https://v6.example.com:18443/)"
  check "IPv4 still works next to it" "204" "$(http -o /dev/null -w '%{http_code}' http://127.0.0.1:18080/generate_204)"
  echo | openssl s_client -connect '[::1]:18443' >/dev/null 2>&1
  ls $PEM | grep -q '^::1$' && ok "no-SNI IPv6 connection gets an IPv6 certificate" || bad "no ::1 certificate"
  stop
else
  echo "skip - no IPv6 loopback here"
fi

echo "== devices (who fails HTTPS)"
PEM2=$D/pem2; mkdir -p $PEM2; cp $PEM/ca.crt $PEM/ca.key $PEM2/; chmod -R a+rwX $PEM2
cat > $D/leases <<'LEASES'
9999999999 00:04:4b:11:22:33 127.0.0.2 living-room 
9999999999 02:11:22:33:44:55 127.0.0.3 pixel-phone *
9999999999 28:cd:c1:aa:bb:03 127.0.0.4 pi-garage *
9999999999 00:1c:62:aa:bb:04 127.0.0.5 bedroom-tv *
9999999999 00:03:93:aa:bb:05 127.0.0.6 laptop *
9999999999 00:ff:ee:aa:bb:07 127.0.0.7
LEASES
printf '# test list\n00-FF-EE   (hex)\t\tTest Maker Ltd\n00FFEE     (base 16)\t\tTest Maker Ltd\n' > $PEM2/oui.txt
openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -keyout $D/other.key -out $D/other-ca.pem -subj "/CN=some-other-ca" -days 3 2>/dev/null
$BIN -f -u root -p 18081 -k 18445 -A 18446 -z $PEM2 -l 2 -L $D/leases -F 8 >>$D/log2 2>&1 &
DPID=$!; sleep 1
bad()  { curl -s -o /dev/null --noproxy '*' --interface $1 --cacert $D/other-ca.pem --resolve "$2:18445:127.0.0.1" "https://$2:18445/"; }
good() { curl -s -o /dev/null --noproxy '*' --interface $1 --cacert $PEM2/ca.crt --resolve "$2:18445:127.0.0.1" "https://$2:18445/"; }
for i in $(seq 1 10); do bad 127.0.0.2 a$i.tracker.net; done     # NVIDIA: a TV box, many failures, must not be listed
for i in $(seq 1 10); do bad 127.0.0.3 b$i.tracker.net; done     # phone without the CA: listed
for i in $(seq 1 3);  do bad 127.0.0.4 c$i.tracker.net; done     # few failures: below the limit
for i in $(seq 1 10); do bad 127.0.0.6 d$i.tracker.net; done     # laptop: many failures ...
for i in $(seq 1 10); do good 127.0.0.6 e$i.tracker.net; done    # ... but it is served too: only some apps refuse
for i in $(seq 1 10); do bad 127.0.0.5 f$i.tracker.net; done     # name says TV
good 127.0.0.7 g1.tracker.net                                     # lease line without a name; make only in oui.txt
sleep 7   # the first pass that matches names and MAC addresses runs 5 seconds after the start
dadmin() { curl -sk --noproxy '*' "https://127.0.0.1:18446$1"; }
DEV=$(dadmin /clients.txt)
row() { echo "$DEV" | awk -F'\t' -v k="$1" '$2==k'; }
has "name from the lease file" "pixel-phone" "$DEV"
has "vendor from the MAC prefix" "NVIDIA" "$DEV"
has "random MAC address is recognised" "Private address" "$DEV"
has "make from oui.txt (read into memory once)" "Test Maker Ltd" "$DEV"
has "lease line without a name is used for its MAC address" "00:ff:ee:aa:bb:07" "$DEV"
has "phone without the CA: does not trust the CA" "Does not trust the CA" "$(row pixel-phone)"
check "the TV box is not listed" "1" "$(row living-room | awk -F'\t' '{print $15}')"
check "a device named TV is not listed" "1" "$(row bedroom-tv | awk -F'\t' '{print $15}')"
check "few failures: not listed" "0" "$(row pi-garage | awk -F'\t' '{print $15}')"
has "few failures: no verdict about the CA" "not enough to be listed" "$(row pi-garage)"
has "a device that is served too is not called untrusting" "certificate pinning" "$(row laptop)"
PAGE=$(dadmin /servstats)
has "page has the devices section" "id=devices" "$PAGE"
has "tile counts devices to check" "Devices to check" "$PAGE"
check "exactly one device needs attention" "1" "$(echo "$PAGE" | grep -o "<div class='n[^']*'>[0-9]*</div><div class=t>Devices to check" | grep -o '>[0-9]*<' | tr -d '<>')"
LIST=$(echo "$PAGE" | sed 's/<details[ >].*//' | sed -n '/id=devices/,$p')
has "the phone is in the list" "pixel-phone" "$LIST"
hasnt "the TV box is not in the list" "living-room" "$LIST"
hasnt "the laptop is not in the list" "laptop" "$LIST"
has "the TV box is in the full list, marked" "usually cannot install a certificate" "$PAGE"
has "the limit is shown" "at least 8 failed handshakes" "$PAGE"
TOK=$(echo "$PAGE" | grep -o "data-t='[0-9a-f]*'" | head -1 | grep -o '[0-9a-f]\{32\}')
curl -sk -o /dev/null "https://127.0.0.1:18446/servstats?ignore=02%3A11%3A22%3A33%3A44%3A55&k=00000000000000000000000000000000"
check "wrong key: nothing ignored" "0" "$(row pixel-phone | awk -F'\t' '{print $15}')"
check "ignore request is answered with a redirect" "303" "$(curl -sk -o /dev/null -w '%{http_code}' "https://127.0.0.1:18446/servstats?ignore=02%3A11%3A22%3A33%3A44%3A55&k=$TOK")"
DEV=$(dadmin /clients.txt)
check "device is now ignored" "1" "$(row pixel-phone | awk -F'\t' '{print $15}')"
has "ignore list is a plain file" "02:11:22:33:44:55" "$(cat $PEM2/clients.ignore)"
has "page says nothing needs attention" "No device needs attention" "$(dadmin /servstats)"
FAILED=$(row pixel-phone | awk -F'\t' '{print $8}')
term $DPID
$BIN -f -u root -p 18081 -k 18445 -A 18446 -z $PEM2 -l 2 -L $D/leases -F 8 >>$D/log2 2>&1 &
DPID=$!; sleep 1.5
DEV=$(dadmin /clients.txt)
check "failure counts survive a restart" "$FAILED" "$(row pixel-phone | awk -F'\t' '{print $8}')"
check "ignored devices stay ignored" "1" "$(row pixel-phone | awk -F'\t' '{print $15}')"
TOK=$(dadmin /servstats | grep -o "data-t='[0-9a-f]*'" | head -1 | grep -o '[0-9a-f]\{32\}')   # a new key after every start
curl -sk -o /dev/null "https://127.0.0.1:18446/servstats?unignore=02%3A11%3A22%3A33%3A44%3A55&k=$TOK"
sleep 0.2
DEV=$(dadmin /clients.txt)
check "unignore works" "0" "$(row pixel-phone | awk -F'\t' '{print $15}')"
term $DPID

echo
echo "sanitizer errors in the log: $(grep -cE 'ERROR: AddressSanitizer|runtime error|ThreadSanitizer' $D/log $D/*.log 2>/dev/null | awk -F: '{s+=$2} END {print s+0}') (want 0)"
SAN=$(grep -hE 'ERROR: AddressSanitizer|runtime error|ThreadSanitizer' $D/log $D/*.log 2>/dev/null | head -3)
[ -z "$SAN" ] || { bad "sanitizer: $SAN"; }
echo "passed: $PASS, failed: $FAIL"
[ $FAIL = 0 ]
