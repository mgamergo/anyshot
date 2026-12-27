#!/usr/bin/env bash
# Writes the file in which electron-updater, the updater of anyshot 0.5.0 and older, looks for a
# new version. The first installer is the default one.
# Usage: packaging/update-feed.sh VERSION OUT INSTALLER...
set -euo pipefail

version="$1" out="$2"
shift 2
sum() { openssl dgst -sha512 -binary "$1" | base64 -w0; }
{
  echo "version: $version"
  echo "files:"
  for f in "$@"; do
    echo "  - url: $(basename "$f")"
    echo "    sha512: $(sum "$f")"
    echo "    size: $(stat -c %s "$f")"
  done
  echo "path: $(basename "$1")"
  echo "sha512: $(sum "$1")"
  echo "releaseDate: '$(date -u +%Y-%m-%dT%H:%M:%S.000Z)'"
} > "$out"
