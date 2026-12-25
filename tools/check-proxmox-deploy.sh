#!/bin/bash
# Fails when deploy/proxmox-deploy.sh does not match the source (someone changed the code and did not
# run tools/build-proxmox-deploy.sh). Compares the script part and the files inside the payload, not
# the compressed bytes, so a different gzip version does not matter.
set -e
cd "$(dirname "$0")/.."
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
tools/build-proxmox-deploy.sh "$TMP/fresh.sh" >/dev/null
split_payload() {   # $1 script, $2 output dir
  mkdir -p "$2/files"
  sed '/^__PIXELSERV_PAYLOAD__$/q' "$1" > "$2/head"
  sed -n '/^__PIXELSERV_PAYLOAD__$/,$p' "$1" | tail -n +2 | base64 -d | tar -xz -C "$2/files"
}
split_payload deploy/proxmox-deploy.sh "$TMP/committed"
split_payload "$TMP/fresh.sh" "$TMP/fresh"
if cmp -s "$TMP/committed/head" "$TMP/fresh/head" && diff -r "$TMP/committed/files" "$TMP/fresh/files" >/dev/null; then
  echo "deploy/proxmox-deploy.sh matches the source"
else
  diff -rq "$TMP/committed/files" "$TMP/fresh/files" || true
  cmp -s "$TMP/committed/head" "$TMP/fresh/head" || echo "the script part differs"
  echo "deploy/proxmox-deploy.sh is out of date: run tools/build-proxmox-deploy.sh and commit the result"
  exit 1
fi
