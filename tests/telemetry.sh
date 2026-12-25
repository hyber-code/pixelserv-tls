#!/bin/bash
# App telemetry classification, end to end: failed handshakes with a server name, learning, the page
# buttons, domains.list. usage: tests/telemetry.sh ./pixelserv-tls   (root; ports 18080/18443/18444)
BIN=$1
export NO_PROXY='*' no_proxy='*'
D=$(mktemp -d); mkdir -p $D/pem
openssl req -x509 -newkey rsa:2048 -nodes -keyout $D/pem/ca.key -out $D/pem/ca.crt -subj "/CN=test-ca" -days 30 2>/dev/null
chmod -R a+rwX $D
pkill -f "[p]ixelserv-tls .*-p 18080" 2>/dev/null; sleep 1
$BIN -f -u root -p 18080 -k 18443 -A 18444 -z $D/pem -l 4 >$D/log 2>&1 &
sleep 2
fail() { echo | timeout 5 openssl s_client -connect 127.0.0.1:18443 -servername "$1" -verify_return_error >/dev/null 2>&1; }
adm() { curl -sk --noproxy '*' "https://127.0.0.1:18444$1"; }
for i in 1 2 3; do fail region$i.app-measurement.com; done        # built in
for i in 1 2 3 4; do fail x.unknown-thing.test; done               # one device, few: watched
for i in 1 2 3; do fail p$i.rotating-thing.test; done              # rotation: learned
fail www.some-ad-site.test                                         # an ordinary blocked site
curl -s --noproxy '*' --cacert $D/pem/ca.crt --resolve ads.example.com:18443:127.0.0.1 -o /dev/null https://ads.example.com:18443/a.js
sleep 1
echo "--- domains.txt"; adm /domains.txt
echo "--- clients.txt"; adm /clients.txt
KEY=$(adm /servstats | sed -n "s/.*data-t='\([0-9a-f]*\)'.*/\1/p" | head -1)
echo "--- key length ${#KEY}"
curl -sk --noproxy '*' -o /dev/null -w 'confirm some-ad-site.test -> %{http_code}\n' "https://127.0.0.1:18444/servstats?dom-confirm=some-ad-site.test&k=$KEY"
curl -sk --noproxy '*' -o /dev/null -w 'not app-measurement.com -> %{http_code}\n' "https://127.0.0.1:18444/servstats?dom-not=app-measurement.com&k=$KEY"
curl -sk --noproxy '*' -o /dev/null -w 'bad key -> %{http_code}\n' "https://127.0.0.1:18444/servstats?dom-confirm=evil.test&k=nope"
fail region9.app-measurement.com; fail www.some-ad-site.test; sleep 1
echo "--- domains.txt after the buttons"; adm /domains.txt
echo "--- folded list"; adm /servstats | grep -oE "All patterns seen in the last 7 days \([0-9]+\)"
echo "--- lists keep open: $(adm /servstats | grep -oE "details id=(dl|tl)|pxopen" | sort -u | tr "\n" " ")"
echo "--- redirect: $(curl -sk --noproxy '*' -o /dev/null -w '%{redirect_url}' "https://127.0.0.1:18444/servstats?dom-forget=none.test&k=x")"
echo "--- HTTPS outcome"; adm /servstats | grep -oE "app telemetry \(expected\)|App telemetry, expected[^<]*<a[^>]*>[^<]*</a> <span class=c>app</span></td><td class=v>[0-9,]*" | sed 's/<[^>]*>/ /g' | tr -s ' ' | head -3
rows() { adm /servstats | grep -oE "<span class=c>(slh|slc|app|dev|slu)</span></td><td class=v>[0-9,]*" | sed 's/<[^>]*>/ /g' | tr -s ' ' | tr '\n' ';'; }
echo "--- chip: $(adm /servstats | grep -oE "class='chip [a-z]+'>[^<]*" | sed "s/.*>//")"
echo "--- notes: $(adm /servstats | grep -oE "<div class=('note[^']*'|note)><b>[^<]*" | sed 's/<[^>]*>//g' | tr '\n' '|')"
echo "--- outcome rows: $(rows)"
echo "--- bar note: $(adm /servstats | grep -oE "Not in the bar[^<]*")"
echo "--- tags: $(adm /servstats | grep -oE "<span class=tag>[^<]*" | sed 's/<[^>]*>//' | sort | uniq -c | tr -s ' ' | tr '\n' ';')"
echo "--- folded line: $(adm /servstats | grep -oE "All patterns seen in the last 7 days[^<]*")"
curl -sk --noproxy '*' -o /dev/null "https://127.0.0.1:18444/servstats?ignore=127.0.0.1&k=$KEY"
echo "--- outcome rows after Ignore on 127.0.0.1: $(rows)"
echo "--- page section"; adm /servstats | grep -o 'App telemetry</h2>.*' | sed 's/<[^>]*>/ /g' | tr -s ' ' | cut -c1-1400
echo "--- log (syslog)"; journalctl --no-pager -q -o cat --since "2 min ago" 2>/dev/null | grep -iE "learned|pattern" | tail -5
pkill -f "[p]ixelserv-tls .*-p 18080" 2>/dev/null; sleep 3
echo "--- domains.list"; cat $D/pem/domains.list
echo "--- clients.dat"; head -4 $D/pem/clients.dat
