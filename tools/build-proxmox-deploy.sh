#!/bin/bash
# Builds deploy/proxmox-deploy.sh: the template + the in-container helper + the source code of this
# checkout (all git-tracked files except the CI workflows, which the container does not need) as a
# base64 payload at the end, so the result is ONE file that needs no download. Run it again after
# every change to the code.
set -e
cd "$(dirname "$0")/.."
VERSION=$(sed -n 's/^AC_INIT(\[pixelserv-tls\], \[\([^]]*\)\].*/\1/p' configure.ac)
OUT=${1:-deploy/proxmox-deploy.sh}
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
# fixed timestamps, owners and modes, so the same source always gives the same file (CI checks this)
git ls-files -z | grep -zvE '^(deploy/proxmox-deploy\.sh|\.github/.*)$' \
  | tar --null -T - --mtime=@0 --owner=0 --group=0 --numeric-owner --mode=go-w -cf - | gzip -9n > "$TMP/src.tgz"
awk -v ct=deploy/proxmox-ct.sh -v ver="$VERSION" '
  /^@CTSCRIPT@$/ { while ((getline l < ct) > 0) print l; next }
  { gsub(/@VERSION@/, ver); print }' deploy/proxmox-deploy.sh.in > "$OUT"
base64 -w 100 "$TMP/src.tgz" >> "$OUT"
chmod 755 "$OUT"
bash -n "$OUT"
echo "built $OUT: version $VERSION, $(wc -c < "$OUT") bytes, source payload $(wc -c < "$TMP/src.tgz") bytes"
