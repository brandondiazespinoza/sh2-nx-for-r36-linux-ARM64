#!/bin/sh
# macOS double-click launcher (Finder) for Silent Hill 2 sh2_recomp.so Generator
set -e
DIR="$(cd "$(dirname "$0")" && pwd)"
cd "$DIR"
python3 "$DIR/builder/generate_bin.py" "$@"
echo ""
printf "Press Enter to close..."
read -r _
