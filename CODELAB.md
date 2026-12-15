# Codelab: prove real-time behaviour on QNX 8.0 — acceptance-test a control loop in 8 steps

**What you'll build:**
- a QNX 8.0 virtual machine
- a 10 ms control loop for a pump station
- an automated acceptance test that proves its response times

You will then break the loop with CPU load, read the kernel flight recorder's verdict, and kill
the loop to prove it fails safe.

**What you'll learn:** resource managers, `devctl`, pulses and timers, `SCHED_FIFO` priorities,
kernel event tracing (`TraceEvent`, `tracelogger`, `traceprinter`), and process supervision.

**Time:** about 45 minutes. **You need:** QNX SDP 8.0 (free non-commercial licence), Linux or
WSL2, Python 3, and this repository.

---

## Step 1: Set up the SDK
```bash
source ~/qnx800/qnxsdp-env.sh
qcc -V 2>&1 | grep gcc_ntox86_64
python3 host/qnxfat.py doctor
```
✅ Checkpoint: `doctor` ends with `RESULT: ready`.

## Step 2: Cross-compile
```bash
python3 host/qnxfat.py build
ls build/    # fatio fatctl logicd fatrun loadgen supervisor
```
The `Makefile` calls `qcc -Vgcc_ntox86_64`. Pass `VARIANT=gcc_ntoaarch64le` to build for a Raspberry Pi instead.

## Step 3: Boot QNX 8.0 in QEMU
```bash
python3 host/qnxfat.py image build
python3 host/qnxfat.py image run        # leave running
```
In a second terminal: `python3 host/qnxfat.py image ip`, then `export QNXFAT_HOST=<that ip>`.
✅ Checkpoint: `ssh root@$QNXFAT_HOST uname -a` prints `QNX ... 8.0.0 ... x86_64`.

## Step 4: Read the plant and the spec
`config/logic.rules` holds four interlocks:
```
Y0 = X4 & !X1 & !X3 & !X2     # pump runs on START unless ESTOP / overload / low level
```
`config/matrix.csv` is the acceptance spec, one requirement per row:
```
1,X4=1,X1,1,Y0,0,30,ESTOP stops the pump
```
This row reads: with START on (preset), set ESTOP (cause), and the pump must stop (effect) within 30 ms.

## Step 5: Deploy and run the good case
```bash
python3 host/qnxfat.py deploy
python3 host/qnxfat.py run good
```
Open `results/good/report.html`. Where do the numbers come from? Open `src/fatio.c` and find `io_devctl()`:
- Every input write and output write is timestamped with `ClockCycles()` inside the resource manager.
- `fatrun` subtracts the two timestamps.

So the test client's own scheduling never enters the measurement. Now look at `src/logicd.c`:
- A `timer_create()` pulse wakes the loop every 10 ms.
- The loop blocks in `MsgReceivePulse()`, with no `sleep()` and no polling.

✅ Checkpoint: 7/7 PASS.

## Step 6: Break it, and let the kernel tell you why
```bash
python3 host/qnxfat.py run bad
```
1. `loadgen` starts one `SCHED_FIFO` priority-50 thread per CPU.
2. The logic runs at 40, so it never gets the CPU.
3. On the first miss, `fatrun` inserts a `FAT_ROW_MISS` marker with `TraceEvent()`, takes a `pidin`
   snapshot, and freezes the `tracelogger` ring buffer with `TraceEvent(_NTO_TRACE_STOP)`.
4. `host/blame.py` decodes `fat_flight.kev` with `traceprinter`.
5. It measures how long `logicd` sat READY between `FAT_ROW_CAUSE` and `FAT_ROW_MISS`, and names who ran instead.

✅ Checkpoint: the report's *Flight recorder* card names `loadgen`.

**Try it:** in `scripts/run_scenario.sh`, change `bad)   LOAD="0:50"` to `0:30`. Redeploy and re-run.
The hogs are now below the logic, and every row passes.

## Step 7: Prove the fail-safe
The *Fault drill* card shows:
- `fatrun` SIGKILLed `logicd`.
- The kernel tore down its connection to `/dev/fat/out`.
- `fatio`'s `close_ocb()` forced the safe state (pump off, horn on). The dead process did not cooperate in any of this.
- The supervisor restarted the logic, and the re-test passed.

See it live in two terminals:
```bash
python3 host/qnxfat.py live                 # terminal A: I/O mimic
ssh root@$QNXFAT_HOST /tmp/fat/fatctl in 4 1  # terminal B: START -> pump runs
```
Then start the system from `run_scenario.sh`, or run `fatio` and `supervisor -- logicd` by hand, and
`kill -9` the `logicd` pid. Watch `trips` increase and the outputs fall to the safe state.

## Step 8: Write your own requirement
1. Add `8,-,X2,1,Y2,1,40,Low level sounds the horn` to `config/matrix.csv`.
2. Run it. It fails, because no rule drives the horn from X2. The FAT just caught a logic gap.
3. Change the horn rule to `Y2 = X0 | X1 | X3 | X2`, then redeploy and re-run. It passes.

Finally, run `python3 host/qnxfat.py run tight`. The 4 ms limits fail against a 10 ms scan. That is a
specification problem, found before commissioning.

---

**Recap:** your acceptance test is now repeatable, measured inside a QNX resource manager, and backed
by kernel evidence when it fails. **Next:** run it on real hardware (`make VARIANT=gcc_ntoaarch64le`),
point `fatio` at real I/O, or add your own plant's matrix.
