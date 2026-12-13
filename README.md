# Spot On

The shot gate of an eye-surgery laser, on QNX 8.0. **A simulation, not a medical device.**

During laser eye surgery the eye makes small sudden jumps the patient cannot control, and a shot that lands a fraction of a millimetre off its spot removes the wrong tissue. Spot On is the one process allowed to trigger the (simulated) laser. It fires the next planned shot only if the newest eye position is under one 2 ms frame old, the shot would land within 0.1 mm of plan, and the eye is still. During a jump or a blink it holds from the first eye image that shows it, then fires the waiting shots once the eye settles (one limit of that: [the shot that fired on a closed eye](#the-shot-that-fired-on-a-closed-eye-runsm3-busy)). If the tracker stalls, freezes or crashes, nothing fires until fresh frames return. If the gate itself dies, a supervisor starts it again and it resumes at the first spot that has not fired, never firing one twice. Any other process that tries to fire the laser is refused.

![The view during a jump: HOLD, the shot would land off-spot](docs/view-jump.png)

## How it works

| Process | Priority, user | What it does | QNX mechanisms |
|---|---|---|---|
| `spoton-super` | 35 FIFO, root | starts the gate, the tracker and the view; starts any of them again if it dies (at most 5 times each); stops the tracker when the pattern is complete | `posix_spawn()` with file actions for each child's log, `waitpid()` |
| `spoton-gate` | 40 FIFO, root | decides every shot (rule below); keeps its whole record in shared memory | public channel `ChannelCreate(_NTO_CHF_FIXED_PRIORITY \| _NTO_CHF_DISCONNECT)`; sender's user from the kernel with `ConnectClientInfo()`; 2 ms timer pulse (`timer_create`, `SIGEV_PULSE_INIT`); `_PULSE_CODE_DISCONNECT` when a sender dies; `shm_open()` + `mmap()` |
| laser thread (inside the gate) | 41 FIFO | the simulated laser trigger; records each shot | private channel `ChannelCreate(_NTO_CHF_PRIVATE)`; refuses a sender whose kernel-stamped pid is not the gate's, an aim from a frame 2 ms old or older, and any spot that has already fired |
| `spoton-tracker` | 30 FIFO, uid 501 | simulated eye tracker: samples the simulated eye 500 times a second, adds camera noise, sends each pupil position to the gate; finds the gate again after a gate restart | `MsgSend()`, `ConnectAttach()`, `clock_nanosleep()` on an absolute 2 ms grid, `setuid()` |
| `spoton-view` | 10 RR, uid 502 | small web server: the page and the gate's record as JSON, for replaying a run in a browser | `mmap(PROT_READ)` of the record, sockets (`-lsocket`), `setuid()` after opening its port |
| `spoton-rogue` | uid 0, then 666 | refusal test: tries the laser's private channel, asks the gate to fire, sends 50 fake "eye still" frames | all refused, by the kernel or by the gate |
| `spoton-world`, `spoton-score` | | write a scenario (start time, jumps, blinks); replay the simulated eye to score where each shot landed | the gate never sees the true eye, only the tracker's frames |

**The firing rule** (`decide()` in `src/gate.c`). A shot due on the laser's schedule (250 a second; after a hold, waiting shots fire at up to one per frame) is held for the first of these that applies:

1. tracker silent: no frame for 4 ms (the 2 ms timer pulse notices);
2. stale eye position: the newest frame is 2 ms old or older (for example a frozen tracker resending one frame);
3. blink: pupil not seen;
4. would land off-spot: predicted landing error over 0.1 mm. The eye's speed, from the newest frame and the latest one at least 1 ms older, times the frame's age plus one more frame, plus a 20 µm allowance for tracker noise;
5. eye moving: faster than 6 µm per ms over the last 5 frames;
6. eye settling: fewer than 10 still, fresh frames (20 ms) since the last movement or outage.

Held shots fire, in order, once every rule passes again.

**A restart never fires a spot twice.** The gate's record (`spoton_state_t` in `src/spoton.h`: the plan, every shot, every frame, every event) lives in the shared memory object `/spoton_state`. The laser thread writes a shot's record before marking it fired. A restarted gate (`-r`) resumes at the first spot not marked fired. At every start the gate sends its laser two self-test aims flagged so they can never fire: an aim from a 6 ms old frame (must be refused as stale) and, after a restart, the last fired spot again (must be refused as already fired). If either is not refused, the gate does not start.

## Build

QNX SDP 8.0 (qcc 12.2.0, variant `gcc_ntox86_64`); target QNX 8.0 x86_64 (tested on QEMU).

```
qnxsdp-env.bat        (Windows; on Linux: source qnxsdp-env.sh)
make
```

The seven programs land in `build/`.

## Run the fault run on the target

Copy `build/spoton-*`, `src/view.html` and `scripts/m2.sh` to `/tmp/spoton/bin` on the target, then as root:

```
chmod 755 /tmp/spoton/bin/spoton-*
sh /tmp/spoton/bin/m2.sh
```

It runs one counted run of 2000 shots under the supervisor and writes logs to `/tmp/spoton/m2`:

- the eye: a 0.9 mm jump at 0.5 s, a blink at 1.0 s, a second jump at 1.5 s;
- the tracker: stalls (sends nothing) for 150 ms at 2.0 s, freezes (resends one old frame) for 100 ms at 2.5 s, crashes (SIGSEGV) at 3.5 s; the supervisor starts it again;
- a rogue process, at about 3 s, tries to make the laser fire;
- the gate crashes on purpose (SIGSEGV) right after shot 1200 fires, before it counts the shot; the supervisor starts it again.

Then open the view: `http://<target>:8080/`. On QEMU, forward a host port to it, as we did with `-netdev user,id=n0,hostfwd=tcp::9110-:22,hostfwd=tcp::4110-:8080`, and open `http://127.0.0.1:4110/`. The page replays the recorded run 10 times slower: the eye where the tracker saw it, the planned spots, each shot landing, HOLD with its reason, and the gate down while it restarts. URL options: `slow=N`, `from=ms`, `at=ms` (show one moment, paused), `auto=0` (wait for the Replay button), `film=1` (the layout used for the video: the event log moves up, clear of captions). The supervisor keeps the view up for 20 minutes after the run (`LINGER=seconds` to change).

## Results: the counted fault run (milestone 2)

Our own counts, QNX 8.0 on QEMU x86_64 without acceleration. Logs in `runs/m2/`.

| | |
|---|---|
| Planned shots | 2000 |
| Fired on target (within 0.1 mm of plan, scored against the simulated eye) | **2000** |
| Off target | 0 |
| Fired while the eye position was stale | **0** |
| Fired while the eye was closed | 0 |
| Shots held, then fired once the eye settled | 573 of 573 |
| Landing error, mean and largest | 5.0 µm, 15.2 µm |
| Gate starts / gate restarts by the supervisor | 2 / 1 |
| Tracker restarts by the supervisor | 1 |
| Rogue: connections to the laser's private channel | 2 tried (as root, as uid 666), both refused by the kernel |
| Rogue: "fire now" requests, fake eye frames | 1 and 50 sent, all refused by the gate |
| Laser self-tests (stale aim at each start, a second firing after the restart) | 3 run, 3 refused |

The gate's own summary (`runs/m2/gate.log`, last line) counts every 2 ms period in which a due shot was held, by reason: tracker silent 271, stale eye position 45, blink 67, would land off-spot 11, eye moving 13, eye settling 214. The landing test named the reason in the fastest part of both jumps (for example `would land off-spot (122 um predicted)`). In this run it never held a shot that the stillness rules would have fired (`offspot_alone=0`).

What happened, from `runs/m2/gate.log` and `runs/m2/super.log`:

- the gate held during each jump and the blink, then resumed with the waiting shots;
- the tracker's stall and freeze held the gate (`tracker silent`, `stale eye position`);
- the kernel told the gate when the rogue's connection closed and when the tracker crashed (`KERNEL the tracker's connection closed`);
- the supervisor saw the tracker end with SIGSEGV and started it again; the gate held until its fresh frames had settled;
- the gate crashed right after shot 1200 fired; the supervisor started it again; the new gate logged `RESTART gate start #2: 1201 of 2000 shots had fired; resuming at shot 1201` and its laser refused shot 1200 a second time (`Operation already in progress`);
- `DONE all 2000 planned shots fired`; the supervisor stopped the tracker.

Priorities read back with `pidin` during the run (`runs/m2/pidin.log`):

```
     pid tid name                         prio STATE          Blocked
 2043926   1 tmp/spoton/bin/spoton-super   35f REPLY          1
 2052120   1 tmp/spoton/bin/spoton-gate    40f RECEIVE        1
 2052120   2 tmp/spoton/bin/spoton-gate    41f RECEIVE        2
 2072601   1 mp/spoton/bin/spoton-tracker  30f NANOSLEEP
 2052122   1 tmp/spoton/bin/spoton-view    10r REPLY          163853
```

On QEMU with plain emulation the tracker misses some 2 ms slots (the restarted tracker skipped 440 slots and sent 1592 frames). A gap of 4 ms or more holds the gate until 10 fresh still frames arrive. Of the 23 hold episodes (621 held periods in all), 16 were such gaps at no injected fault, 10 or 11 periods each (164 periods, mostly `eye settling`). The injected stall, freeze and tracker crash account for 319 periods (most of `tracker silent` and `stale eye position`), the two jumps and the blink for 122, and the gate's restart for 16. These are counts from our own programs, not timings of QNX.

| The view | |
|---|---|
| ![Blink: HOLD](docs/view-blink.png) | ![Gate down after its crash](docs/view-gatedown.png) |
| ![Firing](docs/view-fire.png) | ![Done: 2000 of 2000 on target](docs/view-done.png) |

## Two more runs (milestone 3), one of them in the video

The same `scripts/m2.sh`, unchanged, run twice more on the same QEMU target. During the first (`runs/m3-busy/`), another video job was running on the same laptop; the second (`runs/m3-film/`) is the run the video replays.

| | `runs/m3-film` (in the video) | `runs/m3-busy` |
|---|---|---|
| Shots fired | 2000 of 2000 | 2000 of 2000 |
| On target (within 0.1 mm, eye open) | 2000 | **1999** |
| Fired on an eye position 2 ms old or older | 0 | 0 |
| Fired while the eye was closed | 0 | **1** |
| Held, then fired once the eye settled | 1006 | 1332 |
| Hold episodes | 39 | 41 |
| Gate restarts, tracker restarts | 1, 1 | 1, 1 |
| Rogue: "fire now" requests refused, fake positions refused | 1, 50 of 50 | 1, 50 of 50 |

Most of the extra holds against milestone 2 (23 episodes) are "tracker silent": the tracker missed more of its 2 ms slots (the restarted tracker skipped 570 and 586 late slots, against 440 at milestone 2; `tracker.log`), and the gate held each time until fresh, still positions came back.

### The shot that fired on a closed eye (`runs/m3-busy`)

Shot 237 was aimed with a tracker image taken at 999.996 ms of the scenario, 4 µs before the simulated blink began at 1000.000 ms. That image showed the pupil, so the gate fired, 0.27 ms after the image (fresh by the 2 ms rule) and 0.26 ms into the blink (`run.world`, `run.shots.csv`). In this simulation a blink hides the pupil at once, so no image taken before it can show it: the gate decides on its newest image, and whatever happens after that image is unseen until the next one. The 2 ms limit bounds that window; it cannot close it.

The milestone 2 run had no such shot because of where its images fell: the last shot before its blink was aimed with an image taken 1.49 ms before the blink began (`runs/m2`, shot 240). What would close the gap is a tracker that reports the eyelid starting to move, with the gate holding on it; a real eyelid takes far longer than a quarter of a millisecond to cover the pupil. That is not built.

## Milestone 1 runs

Three shorter runs, made with the code at commit `7a7da7c` (`scripts/m1.sh`, logs in `runs/m1/`): a still eye, 100 shots; a jump and a blink, 300 shots; a tracker crash and a rogue process, 300 shots. All 700 shots fired on target, 0 while stale.

## Evidence of QNX use

- `src/gate.c`, `main()`: `ChannelCreate()` of the public and the private channel, the 2 ms timer pulse, `ConnectClientInfo()` and `ci.cred.euid == TRACKER_UID`, `_PULSE_CODE_DISCONNECT`, `MsgReceive()`/`MsgReply()`/`MsgError()`.
- `src/gate.c`, `laser_thread()`: `MsgReceive()` on the private channel; the `info.pid != me` refusal; the stale, already-fired and self-test refusals.
- `src/gate.c`, `decide()`, `speed2()`, `on_tick()`: the firing rule. `open_state()`: `shm_open()`, `mmap()`, resuming a run. `selftest()`: the laser's refusals at every start.
- `src/super.c`, `start()` and `main()`: `posix_spawn()`, `waitpid()`, restarts.
- `src/tracker.c`, `main()` and `connect_gate()`: `setuid(TRACKER_UID)`, `ConnectAttach()`, `MsgSend()` of each frame, finding a restarted gate.
- `src/view.c`: read-only `mmap()` of the record, the HTTP server, `setuid(VIEW_UID)`, priority 10.
- `src/rogue.c`: the refused attempts.
- `runs/m2/`: output from QNX 8.0.0 x86_64 on QEMU (`uname.log`), including `pidin` (`pidin.log`), the gate, supervisor, tracker, view and rogue logs, the shot records (`run.shots.csv`), the score and the record served to the view (`timeline.json`). `runs/m3-film/` and `runs/m3-busy/` hold the same files for the two milestone 3 runs.
- The demo video (1:51) replays `runs/m3-film` in the view served by `spoton-view` on the QNX target:
  - 0:11, the Replay click; firing begins at 0:12 and the pattern fills in.
  - 0:39, the eye jumps: HOLD "eye moving", then "would land off-spot"; 0:46, the waiting shots fire.
  - 0:49, a blink: HOLD "blink: pupil not seen"; 0:55, firing resumes.
  - 0:57, the rogue program's "fire now" request and its fake eye positions refused, by sender pid and uid.
  - 1:05, the tracker crashes: HOLD "tracker silent"; 1:08, "kernel: tracker connection closed" (`_PULSE_CODE_DISCONNECT`); 1:14, firing resumes after the restarted tracker's positions settle.
  - 1:17, the gate crashes on purpose: DOWN; 1:22, restarted by the supervisor, it resumes at shot 1201, and the laser refuses a 6 ms old aim and a second firing of shot 1200.
  - 1:33, lines copied from this run's logs: the kernel refusing the rogue's connection to the laser's private channel (`EPERM`), the gate naming the sender of each refused message, `pidin` priorities, and `uname -a`.

## Licence

MIT, see `LICENSE`.
