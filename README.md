# QNX-FAT — Factory Acceptance Testing for real-time control logic on QNX 8.0

**Category 4: Developer Tooling & Host Tools** · QNX SDP 8.0 · QEMU x86_64 · cross-compiled with `qcc`

Commissioning engineers sign off control systems against a *cause-and-effect matrix*:
"when ESTOP trips, the pump must stop within 30 ms". Today that is done by hand with a stopwatch
and a spreadsheet. **QNX-FAT automates the sign-off:** it drives simulated inputs into a running
control process on QNX, measures every response time **inside the I/O driver** (so test-client
jitter never pollutes the numbers), and produces a signable HTML report.

Three things make it more than a test script:

1. **Kernel flight recorder.** `tracelogger` keeps the latest kernel events in a RAM ring buffer while
   `TraceEvent()` markers tag every test step. On the first missed deadline the trace is frozen
   (`TraceEvent(_NTO_TRACE_STOP)`), and the host tool decodes it with `traceprinter` and names the
   process that held the CPU while the logic was READY but not running.
2. **`kill -9` drill.** The I/O driver is a resource manager. When the logic process dies, its
   `close_ocb()` handler forces the outputs to a safe state. QNX-FAT kills the logic, measures
   time-to-safe-state, waits for the supervisor to restart it, and re-tests.
3. **Spec checking.** A matrix that asks for 4 ms from a 10 ms scan fails every run, which shows a
   requirement the design can never meet before anyone ships it.

## Architecture
```
 host (WSL2/Linux)                         QNX 8.0 guest (QEMU)
 ─────────────────                         ────────────────────────────────────────────
 host/qnxfat.py  ── ssh/scp ──▶  run_scenario.sh
   build / image / deploy                   fatio      resource manager /dev/fat/in, /dev/fat/out
   run / report / live                       ▲  devctl   (timestamps with ClockCycles, safe state on close_ocb)
 host/blame.py  ◀── .kev + pidin ──         ├─ logicd  SCHED_FIFO 40, timer pulse every 10 ms, rules file
 host/report.py → report.html               │    └ supervisor (restarts it)
                                            ├─ fatrun  SCHED_FIFO 60: matrix rows, drill, flight recorder
                                            ├─ loadgen CPU hogs (the disturbance)
                                            └─ tracelogger -r (ring) at prio 58
```

## QNX-specific technology used
| Feature | Where |
|---|---|
| Resource manager (`resmgr_attach`, `iofunc_*`, `dispatch_*`) with an extended OCB | `src/fatio.c` |
| `close_ocb()` as the fail-safe hook when a client dies | `src/fatio.c` |
| `devctl()` command protocol (`__DIOT`/`__DIOF`) | `src/common/fat_proto.h` |
| Channels + pulses, `timer_create` with `SIGEV_PULSE_INIT`, `timer_getoverrun` | `src/logicd.c` |
| `SCHED_FIFO` priorities, priority inheritance through message passing | all target programs |
| `ClockCycles()` + `SYSPAGE_ENTRY(qtime)`, `_syspage_ptr->num_cpu` | `fat_proto.h`, `loadgen.c` |
| `TraceEvent()` user string markers + `_NTO_TRACE_STOP`, `tracelogger -r`, `traceprinter` | `src/fatrun.c`, `host/blame.py` |
| `posix_spawn` with explicit scheduling, process supervision, `pidin` | `supervisor.c`, `fatrun.c` |
| `mkqnximage` QEMU image | `host/qnxfat.py image` |

## Build & run
Host: Windows 11 + WSL2 Ubuntu 24.04 (or any Linux x86_64). Needs QNX SDP 8.0 (free non-commercial licence).

```bash
source ~/qnx800/qnxsdp-env.sh
python3 host/qnxfat.py doctor          # checks qcc, mkqnximage, qemu, ssh, /dev/kvm
python3 host/qnxfat.py build           # make -> qcc -Vgcc_ntox86_64 -> build/
python3 host/qnxfat.py image build     # once: mkqnximage --type=qemu --arch=x86_64
python3 host/qnxfat.py image run       # boots QNX 8.0 in QEMU (keep this terminal open)
# second terminal (source the env again):
python3 host/qnxfat.py image ip        # guest IP address
python3 host/qnxfat.py deploy          # binaries + config -> /tmp/fat on the guest
python3 host/qnxfat.py run good        # all rows PASS, drill PASS
python3 host/qnxfat.py run bad         # CPU hogs above the logic -> FAIL + root cause
python3 host/qnxfat.py run tight       # impossible spec -> FAIL by design
python3 host/qnxfat.py live            # live I/O mimic on the guest (Ctrl-C to quit)
```
Reports are written to `results/<scenario>/report.html`, with the raw `results.json`, `.kev` traces
and `pidin` snapshot next to them. `python3 host/qnxfat.py demo` runs all three scenarios in a row.

**Connecting to the guest.** The target is picked from `--host`, then `$QNXFAT_HOST`, then
`mkqnximage --getip`. Set `QNXFAT_PORT` for port forwarding. Set `QNXFAT_PASS` to have `sshpass`
type the password. Run the target programs as `root`: attaching `/dev/fat/*` and starting
`tracelogger` both need it. Check the image's login with `mkqnximage --help`. Key login works too:
`image build --ssh-key ~/.ssh/id_ed25519.pub`.

**WSL2 notes.**
- Install the host tools with `sudo apt install make python3 qemu-system-x86 openssh-client sshpass`.
- If `mkqnximage --run` complains about networking, set up the bridge it asks for. Typically that means:
  - `sudo apt install libvirt-daemon-system`
  - put `allow virbr0` in `/etc/qemu/bridge.conf`
- Without `/dev/kvm`, QEMU still runs, just slowly. Windows 11 WSL2 normally exposes KVM.

## Scenarios
| Scenario | Setup | Expected |
|---|---|---|
| `good` | logic at prio 40, CPU hogs at prio 5 | 7/7 rows PASS, drill PASS |
| `bad` | CPU hogs at prio 50 on every CPU | rows FAIL; recorder names `loadgen`; drill PASS once the load stops |
| `tight` | limits of 4 ms against a 10 ms scan | rows FAIL by design; drill PASS |

The drill runs after the CPU load has stopped. Its re-test checks that the restarted logic works
again, using the drill limit. The matrix rows judge timing.

## Testing without a QNX target (emulation harness)
`make sim && make sim-test` (or `python3 host/qnxfat.py sim`) builds the **same sources** on Linux
against `sim/`. That is a thin emulation of the QNX services used:
- resource manager and devctl run over Unix sockets
- pulses use pipes
- timers use `timerfd`

The test then runs `scripts/run_scenario.sh` end-to-end. It checks:
- matrix parsing
- verdict logic
- the drill: safe state on client death, supervisor restart, re-test
- the JSON results
- report generation

**This is for development only:**
- It is not a QNX run, and reports from it carry a "Not a QNX run" banner.
- There is no kernel tracing.
- Real-time behaviour is only approximated.

Host unit tests: `python3 -m unittest discover -s tests`.

## Honest limits
- QEMU timings include host noise and are **not representative of real hardware**. Every report says so.
- A PASS means the matrix rows met their limits in that run. It does not mean the system is free of timing faults.
- The flight recorder needs root and an instrumented kernel. `traceprinter` text varies between
  releases. If the trace can't be decoded, `blame.py` falls back to the `pidin` snapshot taken at the
  moment of the miss.
- The plant (a pump station) is simulated. No real I/O hardware is involved.

## Layout
`src/` target C · `src/common/fat_proto.h` shared protocol · `host/` Python CLI, report, blame (stdlib only) ·
`config/` rules + matrices · `scripts/run_scenario.sh` guest runner · `sim/` Linux emulation harness ·
`tests/` · `CODELAB.md` step-by-step tutorial

License: Apache-2.0.
