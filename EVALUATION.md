# Evaluation - M&R (Moises Ramirez, Rishab Karki)

Every number comes from a file in `evaluation/` unless marked as from a
session transcript. Pi results: `evaluation/soak/`, `soak-insurance/`,
`timing/`, `storage-pi-sdcard.txt`. Denver storage results: the
`final_*.txt` and `storage-*-denver` files.

## 1. Setup

- **Device:** Raspberry Pi 4 Model B, 4 CPUs, Raspberry Pi OS Lite 64-bit
  (Debian 13), kernel `6.18.50+rpt-rpi-v8`; Si7021 on I2C, DS18B20 on
  1-Wire.
- **48-hour soak (proof):** commit `f1ad6db` (the binaries that ran are in
  `evaluation/soak/`). Started 2026-12-08 03:14:36 MST, stopped
  2026-12-10 04:24:26 MST: **49 h 09 m 49 s** (`uptime=176989s` in the
  hub's final heartbeat). Every status line and hourly heartbeat is
  timestamped (`soak-output.txt`, `hub-heartbeats.txt`,
  `supervisor-heartbeats.txt`); the clock was NTP-synced and the boot time
  matches at start and end (`clock-start.txt`, `clock-end.txt`), so the run
  was continuous. 30 s sample interval, fsync every 300 s, `--stale 90`,
  30-day retention.
- **Storage benchmark:** `bench_applog` on denver (20 CPUs, local ext4;
  `final_run1-3.txt`, `final_reps100.txt`) and on the Pi's SD card
  (`storage-pi-sdcard.txt`). Each has an idle phase and a loaded phase
  (one busy-loop worker).

## 2. Latency and timing under idle and loaded CPU

**Storage operations** (µs; denver is the range over four runs):

| Operation | Machine | Idle median | Idle p99 | Loaded median | Loaded p99 |
|---|---|---|---|---|---|
| `applog_append` | denver | 0.7-1.3 | 1.0-2.4 | 0.8-0.9 | 1.1-1.8 |
| fsync every 30 records | denver | 468-558 | 552-948 | 455-471 | 501-588 |
| `applog_append` | Pi SD | 7.8 | 18.3 | 3.1 | 4.3 |
| fsync every record | Pi SD | 3110.2 | 39149.8 | 2973.4 | 6772.8 |
| fsync every 30 records | Pi SD | 2967.4 | 3959.5 | 2944.6 | 5536.3 |

An append only hands 32 bytes to the OS; durability costs the fsync,
~0.5 ms on denver and ~3 ms on the SD card, with spikes to 39 ms (likely
SD-card housekeeping). One load worker did not slow either. A first Pi run
used `/tmp`, which is RAM (tmpfs) on this OS (fsync 0.5 µs); it is kept
only as `storage-pi-tmpfs-INVALID-for-disk.txt` and not used.

**Sampling cadence on the Pi.** The hub does not record arrival times, so
end-to-end latency was not measured. We measured how steadily each reader
keeps its schedule: intervals between stored timestamps, 10 min idle then
10 min with `stress-ng --cpu 4`, 2 s interval, target 2000 ms
(`evaluation/timing/`).

| Stream | Run | Median | p99 | Max | Stdev | Read errors |
|---|---|---|---|---|---|---|
| Si7021 | idle | 2000 | 2002 | 2002 | 0.4 | 0 / 300 |
| Si7021 | loaded | 2000 | 2004 | 2005 | 0.9 | 0 / 300 |
| DS18B20 | idle | 2016 | 2016 | 2016 | 16.0 | 0 / 300 |
| DS18B20 | loaded | 1996 | 2120 | 2132 | 64.4 | **96 / 300** |

The Si7021 stayed within 5 ms of schedule with every core busy. **Under
full load, 32% of DS18B20 reads failed (0% idle).** The likely cause is
that `w1-gpio` times the 1-Wire bus in software, which a saturated CPU
disrupts, while the Si7021 uses the hardware I2C controller (inferred, not
instrumented). Every bad read was rejected, the sensor never went stale,
and hub memory, CPU and counters (`gaps=0 lost=0`) were the same idle and
loaded.

## 3. CPU and memory per process

The hub heartbeat logs `rss_kb` (current VmRSS) and `cpu=` (CPU seconds
since start); the supervisor logs `rss_kb` for itself and each child. No
CPU time is logged for the supervisor or readers, so it was taken from
`ps` just before the soak stopped (`ps-final.txt`, whole seconds).

| Process | RSS hours 1-8 (KB) | RSS hours 9-49 (KB) | CPU time | Utilization |
|---|---|---|---|---|
| hub | 1716 | 1716 | 10.58 s / 176,989 s | 0.006% |
| supervisor | 1500 | 1500 | 0 s | < 0.001% |
| ds18b20_reader | 1352 | 1424 | 1 min 47 s / 176,872 s | 0.06% |
| si7021_reader | 1268 | 1284 (new pid after restart) | 1 s / 144,849 s | < 0.001% |

Memory was flat for 49 h. The only change is a one-time 72 KB step in
`ds18b20_reader` during the hour of the injected fault, flat for the next
41 h (consistent with a first-use allocation on its error path, not a
leak). The hub used 0.04-0.31 s of CPU per hour; idle vs loaded in the
timing runs it was 0.13 vs 0.14 s per 10 min at 1712-1716 KB. The DS18B20
reader's higher CPU fits the software-timed 1-Wire bus being charged to
it. All four processes together used well under 0.1% of one core.

## 4. Domain metric: completeness and detection

Each of the three streams (humidity, air temperature, surface
temperature) should produce one reading per 30 s: 176,989 / 30 ≈ 5,900.

| Stream | Received | OK | Errors | Completeness | Valid |
|---|---|---|---|---|---|
| Si7021 humidity | 5,901 | 5,901 | 0 | 100% | 100% |
| Si7021 air temp | 5,901 | 5,901 | 0 | 100% | 100% |
| DS18B20 surface | 5,900 | 5,877 | 23 | 100% | 99.6% |

Final counters: `received=17702 appended=17702 append_failures=0
rejected=0 gaps=0 lost=0 resets=1 unpaired=0 syncs=589 sync_failures=0`.
The 23 errors are the injected 11.5-minute disconnect; `resets=1` is the
injected `kill -9` (whose restarted reader read once immediately, hence
5,901). Rate: 17,702 / 176,989 s = 0.1000 samples/s, exactly 3 per 30 s.
Decoding `soak.log` afterwards gave `records: 17702` with valid checksums
(`soak-dump.txt`). No gap between status lines exceeded 31 s. The level
correctly stayed `OK` (`wet_hours=0.000`): the room was dry (surface RH
25-37%, far below 80%).

**Condensation ground truth (ice pack, 2026-12-09 22:30-22:52).** The
DS18B20 tip was held on a bagged ice pack and checked by eye
(`fault-notes.txt`, `icepack-window.txt`); dew point 1.7-2.4 °C.

| Time | Tip | Surface / dew (°C) | `condensation` | Agree |
|---|---|---|---|---|
| 22:37:07 | dry | 6.1 / 2.0 | 0 | yes |
| 22:41:54 | dry | 2.1 / 2.1 | 1 | early |
| 22:47:15 | dry | 1.3 / 2.2 | 1 | early |
| 22:51:51 | foggy | 1.4 / 2.2 | 1 | yes |
| after 22:52:49 | dry | 3.3, rising | 0 | yes |

3 of 5 agreed, **0 missed and 2 early**: it flagged condensation when the
surface reached the dew point, ~10 min before fog was visible, and cleared
~50 s after the pack was removed. `surface_rh` crossed 80% at 4.9 °C
(predicted ≈ 5 °C).

## 5. Fault injection

| Failure mode | Injection | Result |
|---|---|---|
| DS18B20 error | Data wire (GPIO4) unplugged in the soak, Dec 8 11:54-12:05 | Rejected on the next read; analysis degraded; recovered on reconnect |
| Stale sensor | Same disconnect (> 90 s without a good reading) | `stale, degraded` 61 s after the first error; `recovered` on reconnect |
| Reader crash | `kill -9 si7021_reader` in the soak, Dec 8 12:08:19 | Restarted and sending again within the same second; 0 lost |
| Lost readings | Not induced | 0 gaps / 0 lost over 49 h, including across the restart |
| Power outage | **Simulated:** last record cut to 16 of 32 bytes | Recovered in every repetition (§6) |
| Storage write failure | **Simulated:** `RLIMIT_FSIZE` | Partial record removed, log valid |
| Si7021 error, hub crash | Not injected on the Pi | Unit tests only (§7 Limitations) |

With the data wire unplugged the kernel returned an all-zero scratchpad
with a valid CRC (`00 ... 00 : crc=00 YES`, `t=0`); the reader rejects it,
so no false 0 °C was stored (`soak-output.txt`):

```
ds18b20_reader: 2026-12-08T11:54:07-07:00: sensor error: reading or parsing w1_slave failed
2026-12-08T11:54:36-07:00 air=22.5C rh=30.1% surface=- ... degraded=1 ...
hub: 2026-12-08T11:55:08-07:00: sensor ds18b20 stale, degraded
hub: 2026-12-08T12:05:37-07:00: sensor ds18b20 recovered
supervisor: 2026-12-08T12:08:19-07:00: si7021_reader (pid 2880) killed by signal 9 (SIGKILL) after 32022.8s
supervisor: 2026-12-08T12:08:19-07:00: started si7021_reader (pid 3616, restart #1): ./si7021_reader --hub ./hub.sock --interval 30
hub: 2026-12-08T12:08:19-07:00: si7021: reader restarted (seq 2135 -> 0)
```

The status line degrades on the first failed read; the separate stale
alert waits 90 s so one glitchy read does not raise an alarm. The hub
classified the sequence drop as a restart, not as lost samples.

## 6. Mechanism comparisons

**D: batched vs per-record fsync.** fsync every 30 records (the design
rate: 3 samples per 30 s, fsync every 5 min) instead of every record was
23.6-27.7x cheaper per record idle and 28.1-30.4x loaded on denver, and on
the Pi SD card **41.4x idle** (116.6 vs 4,829.9 µs per record) and 29.2x
loaded (111.5 vs 3,260.2 µs). The soak did 589 fsyncs, 0 failures.

**D: recovery time** after a simulated cut-off write (median, p99):

| Log size | denver idle (100 reps) | Pi SD idle (10 reps) |
|---|---|---|
| 10,000 records (0.3 MiB) | 7.30 ms, 7.78 ms | 28.2 ms, 29.7 ms |
| 259,200 records (30 days, 7.9 MiB) | 176.9 ms, 181.9 ms | 651.8 ms, 653.3 ms |

Every repetition kept all complete records, removed exactly 16 bytes and
matched the written contents. `test_applog` has 27 tests, 764 checks;
the whole suite passed 7,996 checks normally and under ASan/UBSan on
denver. On the Pi ASan fails at startup (GCC and Clang), so Valgrind was
used: all six test programs clean on the soaked build (Dec 8, from
Rishab's transcript). Valgrind on the Pi earlier found a real bug,
uninitialized padding compared with `memcmp` in `test_no_air`
(`dbf524b`).

**E: separate processes vs one loop.** Each DS18B20 read blocks ~750 ms,
but only in its own process: under full load the DS18B20 failed 32% of
reads while the Si7021 kept its schedule within 5 ms with 0 errors, and
during the 11.5-minute disconnect every Si7021 cycle still produced a
status line on time. One restart in 49 h (the injected kill): it had run
longer than the 60 s stability window, so it restarted with no backoff;
the backoff (1-30 s) is covered by `test_supervisor` (8 tests, 57 checks)
but was not triggered on the Pi. 17,702 samples crossed the Unix sockets
with 0 rejected or lost. `kill -TERM` of the supervisor stopped the
readers, then the hub (final fsync, `shutdown: clean`), all with exit
code 0.

## 7. Limitations

- **End-to-end latency was not measured**, only reader cadence.
- **Si7021 errors and a hub crash were not injected on the Pi**; they are
  covered only by unit tests (`test_sensors`, `test_hub`, `test_ipc`).
- Power loss and a full disk were **simulated** (truncated record,
  `RLIMIT_FSIZE`), not real. Pi recovery was timed with a warm page cache;
  a cold start would be slower. Up to 5 minutes (~30 records) not yet
  fsynced can be lost in a real power cut. Recovery truncates at the
  first bad record, so damage mid-log also drops later good records.
- The storage load test used one busy worker, so contention was low.
  SD-card fsync (~3 ms, p99 up to 39 ms) is ~6x denver's.
- **The DS18B20 is unreliable under heavy load** (32% failed reads).
  Analysis uses a surface temperature only if the *latest* read is valid,
  so it flips to degraded on each failure; using the last valid reading
  younger than `--stale` would ride through it (not changed after the
  feature freeze).
- **The air sensor must be mounted away from the Pi:** near the board the
  Si7021 read 4-8 °C high (`air=29.3C surface=22.7C` on Oct 30, from
  Rishab's transcript; 25.0 vs 20.9 °C on Dec 7 in
  `soak-insurance/soak-output.txt`); 20-30 cm away the gap was ~0.6 °C.
  Surface RH is largely unaffected, but logged air values are biased.
- `wet_hours` and the level live only in hub memory, so a hub restart
  resets them (a reader restart does not); backoff state is lost if the
  supervisor restarts.
- Thresholds (80%/90% surface RH, 5-40 °C, WATCH 6/3 h, RISK 24/12 h) are
  starting values; 80% and 5-40 °C follow ASHRAE 160, but the hours were
  not tuned against long-term ground truth. The level warns of sustained
  dampness; it does not detect mold. The condensation check was one
  ice-pack trial judged by eye.

**Reproducing:** `make bench BENCH_ARGS="--dir /tmp --recover-reps 100"`
on denver (with GCC 15.2); `make bench BENCH_ARGS="--dir $HOME"` on the Pi,
where `/tmp` is RAM. Cadence: `evaluation/timing/run-timing.sh`, then
`python3 evaluation/timing/analyze.py`.
