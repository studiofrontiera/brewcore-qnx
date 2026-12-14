#!/bin/bash
# Boot the BrewCore QEMU image headless, forward the dashboard to the host,
# run the end-to-end system test and capture logs.
#
# We don't use `mkqnximage --run`: its QEMU launcher (runimage) wants a host
# bridge (br0/virbr0 + setuid qemu-bridge-helper), which CI runners lack.
# The command below mirrors what mkqnximage images expect (same as QNX's own
# CI guidance): -kernel output/ifs.bin, disk-qemu.vmdk on IDE, a virtio-net
# NIC (vtnet0 in the guest, configured by DHCP from QEMU's user-mode network
# at 10.0.2.15) and a virtio RNG, plus hostfwd for the dashboard and ssh.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/ci"; mkdir -p "$OUT"
IMG="$ROOT/build/image/output"
ls -la "$IMG" | tee "$OUT/image-files.txt"

IFS_BIN="$IMG/ifs.bin";        [ -f "$IFS_BIN" ] || IFS_BIN=$(ls "$IMG"/ifs*.bin 2>/dev/null | head -1)
DISK="$IMG/disk-qemu.vmdk";    [ -f "$DISK" ]    || DISK=$(ls "$IMG"/*.vmdk "$IMG"/disk* 2>/dev/null | head -1)
[ -n "$IFS_BIN" ] || { echo "no ifs*.bin in $IMG"; exit 1; }

[ -e /dev/kvm ] && [ ! -w /dev/kvm ] && sudo chmod 666 /dev/kvm 2>/dev/null
# -cpu host panicked procnto early on GitHub runners; -cpu max is what QNX CI guidance uses.
if [ -w /dev/kvm ]; then ACCEL=(-enable-kvm -cpu max); else ACCEL=(-cpu max); echo "WARNING: no KVM, using TCG (slow)"; fi

ARGS=(-smp 2 -m 1G "${ACCEL[@]}"
      -kernel "$IFS_BIN"
      -netdev user,id=net0,hostfwd=tcp::8080-:8080,hostfwd=tcp::2222-:22
      -device virtio-net-pci,netdev=net0
      -object rng-random,filename=/dev/urandom,id=rng0 -device virtio-rng-pci,rng=rng0
      -display none -monitor none -serial file:"$OUT/serial.log"
      -pidfile "$OUT/qemu.pid")
if [ -n "$DISK" ]; then
  FMT=raw; [[ $DISK == *.vmdk ]] && FMT=vmdk
  ARGS+=(-drive file="$DISK",if=ide,id=drv0,format=$FMT)
fi
echo "qemu-system-x86_64 ${ARGS[*]}" | tee "$OUT/qemu-cmd.txt"
qemu-system-x86_64 "${ARGS[@]}" > "$OUT/qemu-stdout.txt" 2>&1 &
QPID=$!

UP=0
for i in $(seq 1 150); do            # up to ~5 min (TCG boots are slow)
  if ! kill -0 $QPID 2>/dev/null; then echo "QEMU exited early:"; cat "$OUT/qemu-stdout.txt"; break; fi
  if curl -sf --max-time 3 http://localhost:8080/api/status > /dev/null; then UP=1; break; fi
  sleep 2
done
if [ "$UP" != 1 ]; then
  echo "dashboard never came up on :8080"
  kill $QPID 2>/dev/null
  tail -200 "$OUT/serial.log"
  exit 1
fi
echo "dashboard up after ~$((i * 2)) s"

python3 "$ROOT/tests/system_test.py" http://localhost:8080 | tee "$OUT/system-test.txt"
RC=${PIPESTATUS[0]}
curl -s --max-time 5 http://localhost:8080/api/status > "$OUT/final-status.json"

# Evidence for reviewers: QNX shell output from the running target (non-fatal).
if command -v sshpass >/dev/null; then
  SSH=(sshpass -p qnxuser ssh -p 2222 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o ConnectTimeout=10 qnxuser@localhost)
  "${SSH[@]}" 'uname -a; echo; pidin -p brewsim -p brewctl -p brewsafety -p brewsup -p brewweb; echo; cat /dev/brew/kettle; echo; ls -l /dev/brew; echo; slog2info -b brewsafety 2>/dev/null | tail -20' > "$OUT/qnx-shell.txt" 2>&1 || true
  cat "$OUT/qnx-shell.txt"
fi

# Demo recording for the hackathon video (non-fatal).
if [ "${RECORD_DEMO:-0}" = 1 ]; then
  curl -s --max-time 5 -X POST http://localhost:8080/api/reset > /dev/null
  python3 "$ROOT/tests/record_demo.py" http://localhost:8080 "$OUT/demo" || echo "demo recording failed"
fi
kill $QPID 2>/dev/null
tail -100 "$OUT/serial.log"
exit $RC
