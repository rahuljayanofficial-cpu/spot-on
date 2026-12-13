# Spot On

The shot gate of an eye-surgery laser, on QNX 8.0. **A simulation, not a medical device.**

During laser eye surgery the eye makes small sudden jumps the patient cannot control, and a shot that lands a fraction of a millimetre off its spot removes the wrong tissue. Spot On is the one process allowed to trigger the (simulated) laser. It fires the next planned shot only if the shot would land within 0.1 mm of plan, the eye is still, and the newest eye position is under one 2 ms frame old. During a jump or a blink it holds, then fires the waiting shots once the eye settles. If the tracker stalls or crashes, nothing fires until it restarts. Any other process that tries to fire the laser is refused.

## How it works

| Process | What it does | QNX mechanisms |
|---|---|---|
| `spoton-tracker` | simulated eye tracker: samples the simulated eye 500 times a second, adds camera noise, sends each pupil position to the gate; runs as its own user (uid 501), priority 30 | `ConnectAttach`, `MsgSend`, `clock_nanosleep` on an absolute 2 ms grid, `setuid` |
| `spoton-gate` | decides every shot; priority 40. Holds for: tracker silent, stale frame, blink, eye moving, eye settling (10 still frames = 20 ms), predicted landing beyond 0.1 mm | public channel `ChannelCreate(_NTO_CHF_FIXED_PRIORITY \| _NTO_CHF_DISCONNECT)`; sender identity from the kernel with `ConnectClientInfo`; 2 ms timer pulse (`SIGEV_PULSE_INIT`, `timer_create`); `_PULSE_CODE_DISCONNECT` when a sender dies |
| laser thread (inside the gate) | the simulated laser trigger; records each shot; priority 41 | private channel `ChannelCreate(_NTO_CHF_PRIVATE)`; refuses any sender whose kernel-stamped pid is not the gate's, and any frame older than 2 ms |
| `spoton-rogue` | refusal test: connects to the laser channel, asks the gate to fire, sends fake "eye still" frames | all refused, by the kernel or the gate |
| `spoton-world`, `spoton-score` | write a scenario (start time, jumps, blinks); replay the simulated eye to score where each shot landed | the gate never sees the true eye, only the tracker's frames |

The planned pattern is an even spiral over a 6 mm zone (`-n` shots) or a CSV of `x_um,y_um` (`-p`). The laser's nominal rate is 250 shots a second; after a hold, waiting shots fire at up to one per frame.

## Build

QNX SDP 8.0 (qcc 12.2.0, variant `gcc_ntox86_64`); target QNX 8.0 x86_64 (tested on QEMU).

```
qnxsdp-env.bat        (Windows; on Linux: source qnxsdp-env.sh)
make
```

The programs land in `build/`.

## Run on the target

Copy `build/spoton-*` and `scripts/m1.sh` to `/tmp/spoton/bin` on the target, then run `sh /tmp/spoton/bin/m1.sh` as root. It runs three scenarios and writes logs to `/tmp/spoton/m1`:

1. a still eye, 100 shots;
2. a 0.9 mm jump at 200 ms and a blink at 450 ms, 300 shots;
3. the tracker crashes at 300 ms, a rogue process tries to fire, the tracker restarts; 300 shots.

## Results (milestone 1, our own counts, QNX 8.0 on QEMU x86_64 without acceleration)

| Run | Planned | Fired on target | Off target | Fired while stale | Shots held, then fired after settling |
|---|---|---|---|---|---|
| 1 still eye | 100 | 100 | 0 | 0 | 7, 7 |
| 2 jump and blink | 300 | 300 | 0 | 0 | 164, 164 |
| 3 tracker crash and rogue | 300 | 300 | 0 | 0 | 260, 260 |

In run 3 the kernel refused the rogue's connection to the laser's private channel, as root and as uid 666 (`Operation not permitted`); the gate refused its "fire now" request and all 50 of its fake frames. Logs: `runs/m1/`.

On QEMU with plain emulation the simulated tracker misses some 2 ms slots (it skipped 34 of 221 in run 1); the gate holds on each gap and waits for 10 fresh still frames before firing again. These are counts from our own programs, not timings of QNX.

## Evidence of QNX use

- `src/gate.c`, `main()`: the two channels, the timer pulse, `ConnectClientInfo()` and `ci.cred.euid == TRACKER_UID`, `_PULSE_CODE_DISCONNECT`.
- `src/gate.c`, `laser_thread()`: `MsgReceive()` on the private channel and the `info.pid != getpid()` refusal.
- `src/gate.c`, `decide()`: the firing rule.
- `src/tracker.c`, `main()`: `setuid(TRACKER_UID)`, `ConnectAttach()`, `MsgSend()` of each frame.
- `src/rogue.c`: the three refused attempts.
- `runs/m1/*.log`: output from QNX 8.0.0 x86_64 on QEMU.

## Licence

MIT, see `LICENSE`.
