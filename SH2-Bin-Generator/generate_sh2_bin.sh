#!/bin/sh
# Linux / macOS CLI launcher for Silent Hill 2 sh2.bin Generator
set -e
DIR="$(cd "$(dirname "$0")" && pwd)"
cd "$DIR"
exec python3 "$DIR/builder/generate_bin.py" "$@"
