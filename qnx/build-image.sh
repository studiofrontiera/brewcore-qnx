#!/bin/bash
# Build a QNX 8.0 x86_64 QEMU image with BrewCore baked in.
# Run after: source ~/qnx800/qnxsdp-env.sh && make qnx
#
# mkqnximage keeps its state in ./local (options + local/snippets) and writes
# the image to ./output: output/ifs.bin (boot image, passed to QEMU with
# -kernel) and output/disk-qemu.vmdk (system + data partitions, IDE disk).
# Snippets in local/snippets are matched by prefix (ifs_files.*,
# post_start.*, ...), so ours are named *.custom.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN="$ROOT/build/qnx-x86_64"
IMG="$ROOT/build/image"

for b in brewsim brewctl brewsafety brewsup brewweb brewtest; do
  [ -f "$BIN/$b" ] || { echo "missing $BIN/$b - run 'make qnx' first"; exit 1; }
done
command -v mkqnximage >/dev/null || { echo "mkqnximage not found - source qnxsdp-env.sh"; exit 1; }

mkdir -p "$IMG"
cd "$IMG"

# 1. Let mkqnximage create its own local/ layout (and default snippets) on a
#    first run, so we never depend on how it treats a pre-existing local/.
if [ ! -f local/options ]; then
  mkqnximage --type=qemu --arch=x86_64 --hostname=brewcore --build
fi

# 2. Add the BrewCore snippets and rebuild with the stored options.
mkdir -p local/snippets
sed "s#@BIN@#$BIN#g" "$ROOT/qnx/snippets/ifs_files.custom" > local/snippets/ifs_files.custom
cp "$ROOT/qnx/snippets/post_start.custom" local/snippets/post_start.custom
rm -f local/snippets/post_start          # name used by older revisions of this script
mkqnximage --type=qemu --arch=x86_64 --hostname=brewcore --build

# 3. Check the snippets made it into the generated build files. Missing IFS
#    entries are fatal; the startup-script check only warns, in case
#    mkqnximage keeps post_startup.sh somewhere other than output/build.
ok=1
ls -la output output/build || true
[ -f output/ifs.bin ] || { echo "ERROR: output/ifs.bin not produced"; ok=0; }
if [ -f output/build/ifs.build ] && ! grep -qs "brewsim" output/build/ifs.build; then
  echo "ERROR: brewsim not in output/build/ifs.build (ifs_files snippet ignored?)"; ok=0
fi
grep -rqs "BrewCore: starting" output/build \
  || echo "WARNING: BrewCore start commands not found under output/build (post_start snippet ignored?)"
[ "$ok" = 1 ] || exit 1
echo "image ready in $IMG/output"
