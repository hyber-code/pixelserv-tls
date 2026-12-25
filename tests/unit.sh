#!/bin/bash
# Unit checks for host-name handling (including IPv6 literals) and the certificate cache.
# usage: tests/unit.sh        (needs gcc and the OpenSSL development files; no root, no network)
HERE=$(cd "$(dirname "$0")/.." && pwd)
OUT=$(mktemp -d)
${CC:-gcc} -g -O1 -Wno-format-truncation -fsanitize=address,undefined -I"$HERE" -DVERSION=\"test\" -o "$OUT/unit" "$HERE/tests/unit.c" \
  "$HERE/clients.c" "$HERE/domains.c" "$HERE/util.c" "$HERE/logger.c" -lssl -lcrypto -lpthread || exit 1
ASAN_OPTIONS=detect_leaks=0 "$OUT/unit"
