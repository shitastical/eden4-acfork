#!/usr/bin/env bash
# Upload one built package to the console.
#
# 2026-11-17 incident: a helper iterated the console's /data/pkg listing and
# overwrote 30 unrelated installers with the ACNH package. Destinations are
# therefore hardcoded here and are never derived from anything on the console.
# Do not replace DESTINATIONS with a listing, a glob, or a find.
set -euo pipefail

HOST="${PS4_HOST:-192.168.0.3}"
PORT="${PS4_PORT:-2121}"
REMOTE_DIR="/data/pkg"

# The only files this project may write. Add an entry here deliberately.
# "AnimalCrossing-PS4.pkg" used to be listed here. It is the user's GameCube port, not
# an Eden build target, and uploading over it destroyed that build. Never add it back.
DESTINATIONS=(
  "Animal Crossing New Horizons.pkg"
)

usage() {
  cat <<'EOF'
usage: upload-pkg.sh [--dry-run] [package]

Uploads `package` (default: out/Animal Crossing New Horizons.pkg) over FTP to the
console, to the two ACNH package names only, and verifies each remote size.
EOF
}

dry_run=0
pkg=""
for arg in "$@"; do
  case "$arg" in
    --dry-run) dry_run=1 ;;
    -h|--help) usage; exit 0 ;;
    -*) echo "unknown option: $arg" >&2; usage >&2; exit 2 ;;
    *) pkg="$arg" ;;
  esac
done
pkg="${pkg:-out/Animal Crossing New Horizons.pkg}"

[ -f "$pkg" ] || { echo "no such package: $pkg" >&2; exit 1; }
size=$(stat -c '%s' "$pkg")
[ "$size" -gt 1048576 ] || { echo "refusing $pkg: only $size bytes" >&2; exit 1; }
magic=$(od -An -tx1 -N4 "$pkg" | tr -d ' \n')
[ "$magic" = "7f434e54" ] || { echo "refusing $pkg: not a PS4 package (magic $magic)" >&2; exit 1; }

echo "package:  $pkg ($size bytes)"

remote_size() {
  curl -s --max-time 30 --user anonymous: "ftp://$HOST:$PORT$REMOTE_DIR/" |
    awk -v want="$1" 'index($0, want) > 0 { print $5; exit }'
}

failed=0
for name in "${DESTINATIONS[@]}"; do
  url_name="${name// /%20}"
  url="ftp://$HOST:$PORT$REMOTE_DIR/$url_name"
  if [ "$dry_run" -eq 1 ]; then
    echo "would upload -> $name (currently $(remote_size "$name" || echo '?') bytes)"
    continue
  fi
  curl -sS --max-time 600 --user anonymous: -T "$pkg" "$url" \
    -w "uploaded %{size_upload} bytes -> $name\n"
  got=$(remote_size "$name")
  if [ "$got" = "$size" ]; then
    echo "verified $name: $got bytes"
  else
    echo "MISMATCH $name: remote ${got:-?} bytes, expected $size" >&2
    failed=1
  fi
done
exit "$failed"
