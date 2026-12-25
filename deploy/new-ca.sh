#!/bin/bash
# Replace the CA with a new one (default 5 years) and start with fresh certificates.
#   sudo bash deploy/new-ca.sh                  # auto-finds the certificate folder, 5 years
#   sudo DAYS=3650 bash deploy/new-ca.sh        # another lifetime (days)
#   sudo CERT_DIR=/path/to/certs bash deploy/new-ca.sh
# The old CA and every certificate made from it are moved to <folder>/old-ca-<date-time>/ (nothing is
# deleted). Statistics, the device list, the ignore list and oui.txt are kept. Afterwards the new
# ca.crt must be installed on your devices. Docker: set CONTAINER=<name> (default pixelserv-tls).
set -euo pipefail

DAYS="${DAYS:-1825}"
CONTAINER="${CONTAINER:-pixelserv-tls}"
TS="$(date +%Y%m%d-%H%M%S)"

[ "$(id -u)" = 0 ] || { echo "Run as root: sudo bash $0"; exit 1; }
command -v openssl >/dev/null || { echo "openssl is not installed"; exit 1; }
case "$DAYS" in ''|*[!0-9]*) echo "DAYS must be a number"; exit 1;; esac

if [ -z "${CERT_DIR:-}" ]; then
  for d in /var/lib/pixelserv /var/cache/pixelserv ./certs; do
    [ -f "$d/ca.crt" ] && { CERT_DIR="$d"; break; }
  done
fi
[ -n "${CERT_DIR:-}" ] && [ -d "$CERT_DIR" ] || { echo "certificate folder not found: set CERT_DIR=/path"; exit 1; }
CERT_DIR="$(readlink -f "$CERT_DIR")"
echo "certificate folder: $CERT_DIR"
[ -f "$CERT_DIR/ca.crt" ] && echo "current CA: $(openssl x509 -in "$CERT_DIR/ca.crt" -noout -enddate 2>/dev/null)"

OWNER="$(stat -c '%u:%g' "$CERT_DIR")"
SVC=""; DOCKER=""
if command -v systemctl >/dev/null && systemctl cat pixelserv-tls >/dev/null 2>&1; then SVC=pixelserv-tls
elif command -v docker >/dev/null && docker inspect "$CONTAINER" >/dev/null 2>&1; then DOCKER="$CONTAINER"; fi

OLD="$CERT_DIR/old-ca-$TS"
echo "undo if anything goes wrong: stop pixelserv-tls, move the files from $OLD back into $CERT_DIR, start it"
echo "== stopping pixelserv-tls (it saves its statistics)"
if [ -n "$SVC" ]; then systemctl stop "$SVC"
elif [ -n "$DOCKER" ]; then docker stop "$DOCKER" >/dev/null
else echo "no systemd service or Docker container found: make sure pixelserv-tls is stopped, then press Enter"; read -r _; fi

echo "== moving the old CA and certificates to old-ca-$TS (kept, not deleted)"
mkdir "$OLD"; chmod 700 "$OLD"
for f in "$CERT_DIR"/*; do
  n="$(basename "$f")"
  case "$n" in
    stats.dat|clients.dat|clients.ignore|domains.list|oui.txt|prefetch|old-ca-*) ;;
    *) [ -f "$f" ] && mv "$f" "$OLD/" ;;
  esac
done

echo "== creating the new CA ($DAYS days)"
openssl req -x509 -newkey rsa:2048 -nodes -days "$DAYS" -sha256 \
  -keyout "$CERT_DIR/ca.key" -out "$CERT_DIR/ca.crt" -subj "/CN=pixelserv-tls CA $(date +%Y-%m-%d)" \
  -addext "basicConstraints=critical,CA:TRUE" -addext "keyUsage=critical,keyCertSign,cRLSign" 2>/dev/null
chown "$OWNER" "$CERT_DIR/ca.key" "$CERT_DIR/ca.crt"
chmod 600 "$CERT_DIR/ca.key"; chmod 644 "$CERT_DIR/ca.crt"

echo "== starting pixelserv-tls"
if [ -n "$SVC" ]; then systemctl start "$SVC"; sleep 2; systemctl is-active "$SVC" || true
elif [ -n "$DOCKER" ]; then docker start "$DOCKER" >/dev/null; sleep 2
else echo "start pixelserv-tls yourself now, then press Enter"; read -r _; fi

echo "== check"
code="$(curl -s --noproxy '*' --cacert "$CERT_DIR/ca.crt" --resolve ca-check.example.com:443:127.0.0.1 -o /dev/null -w '%{http_code}' https://ca-check.example.com/ 2>/dev/null || true)"
echo "https (want 200): ${code:-fail}"
if [ "$code" != 200 ]; then
  echo "FAILED: pixelserv-tls does not answer HTTPS with the new CA on 127.0.0.1:443."
  echo "Check: journalctl -u pixelserv-tls -n 30 (or docker logs $CONTAINER)."
  echo "Undo: stop pixelserv-tls, move the files from $OLD back into $CERT_DIR, start it."
  exit 1
fi
echo "new CA: $(openssl x509 -in "$CERT_DIR/ca.crt" -noout -subject -enddate)"
cat <<EOF

DONE. NEXT (this is the only manual part):
  1. Copy $CERT_DIR/ca.crt to every device (or open https://<server-ip>:4443/ca.crt on the device).
  2. Install it as a trusted root certificate and remove the old pixelserv-tls CA from the device.
  3. Never share $CERT_DIR/ca.key.
Undo (go back to the old CA): stop the service, move the files from $OLD back into $CERT_DIR, start it.
EOF
