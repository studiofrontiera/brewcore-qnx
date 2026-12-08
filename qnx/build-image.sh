#!/bin/bash
# Build a QNX 8.0 x86_64 QEMU image with BrewCore baked in.
# Run after: source ~/qnx800/qnxsdp-env.sh && make qnx
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN="$ROOT/build/qnx-x86_64"
IMG="$ROOT/build/image"
mkdir -p "$IMG/local/snippets"
sed "s#@BIN@#$BIN#g" "$ROOT/qnx/snippets/ifs_files.custom" > "$IMG/local/snippets/ifs_files.custom"
cp "$ROOT/qnx/snippets/post_start" "$IMG/local/snippets/post_start"
cd "$IMG"
mkqnximage --type=qemu --arch=x86_64 --hostname=brewcore --build
echo "image ready in $IMG/output"
