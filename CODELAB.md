# Codelab: Build Your First QNX Resource Manager — a Deadline Watchdog for a Simulated Medical Monitor

> **Status: verified end-to-end.** Every command and console excerpt
> below is from a real run on 2026-12-10: QNX SDP 8.0 on an Ubuntu
> 24.04 host, QNX 8.0.0 x86_64 target under QEMU (TCG, no KVM). Full
> unedited logs are in [`proof/`](proof/): `build-qnx.log`,
> `mkqnximage.log`, `qemu-console.log`, and the repeatable
> `run-qemu-demo.exp` expect script.

**You will build:** a QNX 8.0 application where three periodic sensor
tasks are supervised by a deadline watchdog, and the whole system is
exposed to other processes as `/dev/medipulse` — a resource manager you
can `cat` and write commands to, exactly like a device driver.
**Time:** ~45 minutes. **You need:** a Linux/Windows host, the free QNX
SDP 8.0 licence, and QEMU (no hardware).

## Step 0 — Get the free QNX SDP 8.0 licence

1. Create a myQNX account at qnx.com (email + password; the password
   must be alphanumeric-only — a QNX rule that bites everyone once).
2. Accept the free non-commercial licence at
   [qnx.com/getqnx](https://www.qnx.com/getqnx). It is deployed to your
   account's License Manager (qnx.com/account/dashboard) as a licence
   key string — there is no downloadable licence file.
3. Download and install QNX Software Center (QSC), activate the key,
   then install the SDP 8.0 baseline package `com.qnx.qnx800`. From the
   QSC command-line tools this is:

   ```sh
   qnxsoftwarecenter_clt -addLicenseKey <your-key>
   qnxsoftwarecenter_clt -cleanInstall -mirrorBaseline qnx800 \
       -installBaseline com.qnx.qnx800 \
       -myqnx.user <your-email> -myqnx.password <your-password>
   ```

   Note: package download requires your myQNX credentials — the licence
   key alone does not grant repository access. The install lands in
   `~/qnx800` and takes ~10 minutes.

## Step 1 — Boot QNX 8.0 in QEMU

Build a QEMU target image with `mkqnximage` (ships with the SDP):

```sh
source ~/qnx800/qnxsdp-env.sh
mkdir ~/qnxvm && cd ~/qnxvm
mkqnximage --type=qemu --arch=x86_64 \
    --ssh-ident=~/.ssh/id_ed25519.pub --build
```

Real output (see `proof/mkqnximage.log`):

```text
Building disk
Generating system partition . . .
Generating data partition . . .
Generating ifs . . .
Building boot partition . . .
Building disk . . .
Target type: qemu
Architecture: x86_64
```

Boot it headless with the serial console attached:

```sh
qemu-system-x86_64 -smp 2 -cpu max -m 512M \
  -drive file=output/disk-qemu.vmdk,if=ide,id=drv0 \
  -netdev user,id=net0,hostfwd=tcp::5500-:22 \
  -device virtio-net-pci,netdev=net0 \
  -kernel output/ifs.bin -display none -serial mon:stdio
```

Checkpoint — the console ends with:

```text
Startup complete
QNX noname 8.0.0 2026/10/30-09:10:05EDT x86pc x86_64

# uname -a
QNX noname 8.0.0 2026/10/30-09:10:05EDT x86pc x86_64
```

> **Gotcha we hit:** in the stock image `sshd` memory-faulted during
> startup (`---> Starting sshd` / `Memory fault (core dumped)`), so
> `scp`/`ssh` never came up. Workaround: embed the binary in the data
> partition via `local/snippets/data_files.custom` in the image tree
> (it lands at `/data/home/root/medipulse`) and drive everything over
> the serial console. The commands on target are identical either way.

## Step 2 — Hello, qcc: cross-compile and deploy

```sh
source ~/qnx800/qnxsdp-env.sh
make qnx        # qcc -Vgcc_ntox86_64, -Wall -Wextra, zero warnings
```

Real build log (`proof/build-qnx.log`):

```text
qcc -Vgcc_ntox86_64 -std=c11 -Wall -Wextra -O2 -Iinclude \
    -o build/medipulse src/medipulse.c src/main_qnx.c -lm
Built build/medipulse for QNX 8.0 (x86_64).
```

The binary is 23,928 bytes of ELF x86-64 QNX. Copy it to the target
(`scp`, or the data-partition trick above) and run it:

```text
# /data/home/root/medipulse > /tmp/medipulse.log 2>&1 &
[1] 442370
# cat /tmp/medipulse.log
[  0.001] MediPulse RT starting on QNX 8.0 (simulated patient monitor — not a medical device)
[  0.010] supervisor running (tick 10 ms, prio 30)
[  0.010] ecg sensor task running (period 100 ms, prio 25)
[  0.011] spo2 sensor task running (period 500 ms, prio 20)
[  0.012] resp sensor task running (period 1000 ms, prio 15)
[  0.017] resource manager attached at /dev/medipulse
  HR  72 bpm | SpO2 98.0 % | Resp 14 /min | alarm none     | supervisor NORMAL | pump RUNNING
```

## Step 3 — Periodic tasks the QNX way: timer pulses

Why pulses beat `sleep` loops for periodic RT work: a `sleep` loop
drifts by its own execution time every iteration; a `CLOCK_MONOTONIC`
timer delivering a pulse has an absolute schedule, and the receiving
thread blocks in `MsgReceivePulse` consuming zero CPU.

Walk through `pulse_timer_start()` in `src/main_qnx.c`:
`ChannelCreate` → `ConnectAttach` → `SIGEV_PULSE_INIT` →
`timer_create(CLOCK_MONOTONIC)` → `MsgReceivePulse`.

The dashboard prints measured jitter (period error) per sensor. Under
QEMU TCG emulation we measured ECG mean jitter ~0.3–1.6 ms with
occasional ~7 ms spikes — that is emulator scheduling noise, not QNX;
on real hardware expect microseconds.

**Exercise:** change the ECG period in `include/medipulse.h` and watch
the jitter dashboard and the watchdog deadline (two periods + 50 ms)
react.

## Step 4 — The portable safety core (test before you target)

`include/medipulse.h` + `src/medipulse.c`: vitals simulation, alarm
thresholds, watchdog state machine, pump interlock — zero OS calls.
The identical code that runs on QNX is unit-tested on the host:

```sh
make test
# 6060 checks, 0 failures
```

The checks cover deadline boundaries (the 250 ms ECG deadline),
recovery hysteresis, and the flapping-sensor case. Lesson: verify
safety logic where iteration is fast; deploy the identical object code
to the target.

## Step 5 — Your first resource manager: /dev/medipulse

The QNX idea: a driver is just a process that answers messages; the
pathname namespace *is* the API.

Walk through `dispatch_create` → `iofunc_func_init` → overriding
`io_read`/`io_write` → `resmgr_attach(..., "/dev/medipulse", ...)` in
`src/main_qnx.c`. Then, from any shell on the target:

```text
# cat /dev/medipulse
MediPulse RT status
  heart_rate_bpm : 72.2
  spo2_pct       : 98.8
  resp_rate_brpm : 13.7
  alarm          : none (reasons 0x00)
  supervisor     : NORMAL (faults 0)
  pump           : RUNNING (halts 0)
  restarts       : ecg 0, spo2 0, resp 0
  jitter mean ms : ecg 1.097, spo2 0.000, resp 0.000
commands: inject spo2-drop|tachycardia|apnea on|off ; stall ecg|spo2|resp on|off ; reset
```

No custom client needed — `cat` and `echo` are the test harness.

## Step 6 — The watchdog: detect, safe-state, restart, recover

Deadline rule: a sensor that misses two periods + 50 ms slack is
declared hung (ECG: 2×100 + 50 = 250 ms).

**Equipment fault** — hang the ECG task:

```text
# echo "stall ecg on" > /dev/medipulse
[ 29.768] command via /dev/medipulse: stall ecg on
[ 29.969] WATCHDOG: deadline missed -> SAFE STATE, pump halted
[ 29.973] WATCHDOG: supervised restart requested for ecg
[ 29.975] PUMP HALTED
[ 30.047] ecg sensor restarted by supervisor, resynchronised
[ 31.060] WATCHDOG: sensors fresh for 1000 ms -> NORMAL
[ 31.061] PUMP RUNNING
```

Detected 201 ms after the stall command (deadline budget 250 ms),
pump halted, sensor restarted and resynchronised, and recovery only
after a full 1 s of fresh heartbeats — the hysteresis that stops a
flapping sensor from bouncing the pump on and off.

**Patient alarm** — desaturate the simulated patient instead:

```text
# echo "inject spo2-drop on" > /dev/medipulse
[  3.275] command via /dev/medipulse: inject spo2-drop on
[  6.779] ALARM WARNING (reasons 0x04)
[ 10.695] ALARM CRITICAL (reasons 0x04)
[ 10.696] PUMP HALTED
# echo "inject spo2-drop off" > /dev/medipulse
[ 17.566] command via /dev/medipulse: inject spo2-drop off
[ 19.187] ALARM WARNING (reasons 0x04)
[ 24.358] ALARM none (reasons 0x00)
```

Status mid-event confirms the interlock (`cat /dev/medipulse`):
`spo2_pct : 87.6`, `alarm : CRITICAL`, `pump : HALTED`. Two different
failure classes — patient vs. equipment — one rule: fail safe.

Finally, prove the scheduling design on target:

```text
# pidin | grep -i medipulse
  442370   1 data/home/root/medipulse      10r RECEIVE
  442370   2 data/home/root/medipulse      30f RECEIVE
  442370   3 data/home/root/medipulse      25f RECEIVE
  442370   4 data/home/root/medipulse      20f RECEIVE
  442370   5 data/home/root/medipulse      15f RECEIVE
```

Supervisor 30f > ECG 25f > SpO2 20f > respiration 15f (fixed
priority), resource manager 10r. Every thread blocked in `RECEIVE` —
zero busy-waiting.

## Step 7 — Priority inheritance: bounded blocking

The shared-state mutex uses `PTHREAD_PRIO_INHERIT`. The inversion
scenario: a low-priority `cat /dev/medipulse` client holds the mutex
while a medium-priority sensor preempts it, and the supervisor (30)
waits unboundedly. With priority inheritance the holder temporarily
runs at the supervisor's priority, so blocking is bounded by one
critical section. QNX makes that bound explicit and analysable —
exactly what a medical-device safety case needs.

**Exercise:** remove the protocol attribute in `src/main_qnx.c` and
reason about worst-case supervisor latency under a chatty `cat` loop.

## Step 8 — Where to go next

- `slog2` structured logging: `make qnx SLOG2=1` (links `-lslog2` —
  forgetting it is the classic first link error; ours is preserved in
  `proof/build-qnx.log`).
- Security policies restricting who may write to `/dev/medipulse`.
- Respawning a crashed sensor *process* from the supervisor (here the
  restart is a deterministic in-process state reset + resync).
- Moving the same source to Raspberry Pi 4/5:
  `make qnx ARCH=aarch64le`.

## What you learned

Resource managers and the pathname namespace, pulse-based periodic
tasks, fixed-priority scheduling, priority inheritance, and a
watchdog/safe-state pattern you can reuse in any safety-critical QNX
design — each step verified on a real QNX 8.0 target, with the full
console transcript in [`proof/qemu-console.log`](proof/qemu-console.log).
