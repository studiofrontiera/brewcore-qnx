# BrewCore

**Deterministic pour-over coffee on QNX.** A real-time brew controller that holds water temperature within ±0.2 °C, pours to the gram on a timed profile, survives its own crashes mid-pour, and learns each drinker's taste on the device.

Built for the QNX Global Hackathon 2026 by FRONTIERA SpA, an AI studio in Santiago de Chile.

**Demo video:** _link added at submission_ · **CI evidence** (serial boot log, system test output, QNX shell, demo recording) is published on the [`ci-evidence`](../../tree/ci-evidence) branch by every build.

![BrewCore dashboard running on QNX 8.0 in QEMU, right after the controller was SIGKILLed mid-brew](docs/dashboard.png)

## Why

Specialty coffee is a control problem. A V60 brew depends on water temperature, pour weight, pour timing and grind. Baristas fight variance by hand; prosumer machines hide it behind closed firmware. BrewCore treats a coffee brewer like what it is: a small safety-relevant appliance with a heater, a pump and hot water. That needs hard real-time control and a safety architecture that does not trust the controller. That is what QNX is for.

## What it does

* **100 Hz control loop** driven by a QNX timer pulse at `SCHED_FIFO` priority 40: PID on the heater, feed-forward + PI on pump flow, and a pour-profile state machine (heat, bloom, N pours, drawdown).
* **Hardware as resource managers.** `/dev/brew/kettle`, `/dev/brew/scale` and `/dev/brew/pump` are served by `brewsim`, a QNX resource manager. `cat /dev/brew/kettle` prints live state; control goes through `devctl()`. In this build the hardware is a 1 kHz physics model (kettle thermals, pump, dripper drawdown, extraction chemistry) so the full stack runs in QEMU. On a board the same devctl contract is served by real drivers.
* **Independent safety monitor** (`brewsafety`, priority 50, 200 Hz) in its own address space:
  * controller heartbeat lost for 50 ms: outputs forced off;
  * lost for 500 ms (hung, not crashed): controller `SIGKILL`ed using the kernel-verified pid from `MsgReceive` info;
  * over-temperature, dry boil, or frozen sensor: latched e-stop that cuts power even if the heater relay is welded shut;
  * every event goes to `slog2`.
* **Crash-proof brewing.** The controller checkpoints its state to POSIX shared memory every tick. `brewsup` restarts it within ~100 ms and it resumes mid-pour at the right gram.
* **Priority-correct dashboard.** `brewweb` runs at normal priority and talks to the controller by QNX message passing, so each request runs at the client's priority. A busy UI never delays a control tick.
* **On-device taste coach.** After a cup you tell it "sour, 2/5". Barista rules give the direction (sour = under-extracted: grind finer, brew hotter), and a small Gaussian-process model over grind, temperature and ratio, fitted to your past scores, picks the step size. No cloud, no API key, about 300 lines of C.
* **Fault injection from the UI**: kill the controller, hang it, weld the heater relay, freeze the thermistor. Watch the system stay safe.

## Architecture

```
            +-----------+   devctl    +-------------------------------+
            |  brewctl  |<----------->|  brewsim (resource manager)   |
 timer ---->|  100 Hz   |             |  /dev/brew/kettle scale pump  |
 pulse      |  FIFO 40  |             |  1 kHz physics / real drivers |
            +-----+-----+             +---------------+---------------+
     heartbeat    |  ^ MsgSend                        ^ devctl (e-stop)
     pulse        v  |                                |
            +-----------+   SIGKILL if hung   +-------+------+
            | brewsafety|-------------------->|   brewctl    |
            |  FIFO 50  |                     +--------------+
            +-----------+                            ^ respawn
            +-----------+  MsgSend (prio inherit)    |
            |  brewweb  |---------------------> +---------+
            |  :8080    |                       | brewsup |
            +-----------+                       +---------+
```

| Process | Role | QNX features |
|---|---|---|
| `brewsim` | brewer hardware | resource manager (`resmgr_attach`, `iofunc`, custom `devctl`), FIFO physics thread, `clock_nanosleep` |
| `brewctl` | controller | `name_attach`, timer → pulse, `MsgReceive`, priority inheritance, `shm_open` checkpoint |
| `brewsafety` | safety monitor | independent process, heartbeat pulses, `_msg_info` sender pid, `slog2` |
| `brewsup` | supervisor | `posix_spawn`, restart policy |
| `brewweb` | dashboard + JSON API | sockets, `name_open`/`MsgSend` |

## Build and run

**QNX version:** QNX SDP 8.0 (free non-commercial licence: <https://qnx.com/getqnx>)
**Targets:** x86_64 QEMU (primary target), aarch64le (Raspberry Pi 4, builds; hardware drivers not included)
**Toolchain:** `qcc` (gcc 12 based) from SDP 8.0, `mkqnximage` for the QEMU image

```bash
source ~/qnx800/qnxsdp-env.sh
make qnx                       # x86_64 binaries in build/qnx-x86_64
make qnx ARCH=aarch64le        # Raspberry Pi 4
bash qnx/build-image.sh        # QEMU image with BrewCore started at boot
bash qnx/run-ci.sh             # boot headless, forward :8080, run system test
```

Open <http://localhost:8080>. On the target shell you can also try:

```sh
cat /dev/brew/kettle
pidin -p brewctl
slog2info -b brewsafety
```

**Without QNX** (UI work and unit tests only, not the real system):

```bash
make host && ./build/host/brewweb 8080
```

**CI:** `.github/workflows/build.yml` runs unit tests on every push. With the repository secrets `MYQNX_USER` / `MYQNX_PASSWORD` and the variable `QSC_INSTALLER_URL` set, it installs SDP 8.0 headless, cross-compiles both architectures, boots the image in QEMU and runs `tests/system_test.py` (full brew, kill, hang, overheat, reset).

## Tests

* `tests/test_brew.c`: control accuracy (±2 g pour, ±0.5 °C), extraction physics ordering, coach directions, GP learning.
* `tests/system_test.py`: end-to-end against the running system, including fault injection.

## Honest limits

* In CI the target is a single-vCPU QEMU guest under nested KVM on a shared GitHub runner (`-cpu Skylake-Client`; `-cpu max`/`host` made procnto panic at boot there). The host can pause the whole VM, so about 0.1% of control ticks wake more than 1 ms late in that environment. That is host jitter, visible on the dashboard; on bare metal or a dedicated KVM host it should be far lower.

* Hardware is simulated. Extraction (EY/TDS) comes from the simulated refractometer, calibrated to land in the SCA "ideal" box for a standard 15 g / 1:16 / 93 °C / medium grind recipe.
* The taste coach is a small statistical model, not a large language model. That is deliberate: it runs on the device in microseconds and needs no network.

## Roadmap

Real drivers (NTC via ADC, SSR via PWM, HX711 load cells) on Raspberry Pi 4; espresso pressure profiling; shared recipes for a coffee club.

## License

Apache License 2.0. © 2026 FRONTIERA SpA.
