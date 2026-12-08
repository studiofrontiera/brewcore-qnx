#!/bin/bash
# Boot the BrewCore QEMU image headless, forward the dashboard to the host,
# run the end-to-end system test and capture logs + dashboard screenshots.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/ci"; mkdir -p "$OUT"
IMG="$ROOT/build/image/output"
ls -la "$IMG" | tee "$OUT/image-files.txt"
DISK=$(ls "$IMG"/*.vmdk "$IMG"/*.img "$IMG"/disk* 2>/dev/null | head -1)
IFS_BIN=$(ls "$IMG"/ifs*.bin 2>/dev/null | head -1)
ACCEL=""; [ -e /dev/kvm ] && sudo chmod 666 /dev/kvm && ACCEL="-enable-kvm -cpu host"
ARGS=(-smp 2 -m 1024 $ACCEL -nographic -serial file:"$OUT/serial.log"
      -netdev user,id=n0,hostfwd=tcp::8080-:8080,hostfwd=tcp::2222-:22
      -device virtio-net-pci,netdev=n0)
if [ -n "$IFS_BIN" ]; then ARGS+=(-kernel "$IFS_BIN"); fi
if [ -n "$DISK" ]; then ARGS+=(-drive file="$DISK",if=virtio,format=$( [[ $DISK == *.vmdk ]] && echo vmdk || echo raw)); fi
echo "qemu-system-x86_64 ${ARGS[*]}" | tee "$OUT/qemu-cmd.txt"
qemu-system-x86_64 "${ARGS[@]}" &
QPID=$!
for i in $(seq 1 120); do
  curl -sf http://localhost:8080/api/status > /dev/null && break
  sleep 2
done
python3 "$ROOT/tests/system_test.py" http://localhost:8080 | tee "$OUT/system-test.txt"
RC=${PIPESTATUS[0]}
curl -s http://localhost:8080/api/status > "$OUT/final-status.json"
kill $QPID 2>/dev/null
tail -100 "$OUT/serial.log"
exit $RC
