# Evaluation - M&R (Moises Ramirez, Rishab Karki)

Items marked **TODO (Rishab)** are Pi and Mechanism E results that are
still to be filled in. Every number in this report comes from a log or
result file in this repository.

## 1. Setup

- **Device:** Raspberry Pi 4 Model B, Si7021 (I2C), DS18B20 (1-Wire).
  TODO (Rishab): OS and kernel version, commit hash (`git describe` from
  the hub startup line).
- **Soak run:** TODO (Rishab): start time, end time, and duration, taken
  from the hub and supervisor logs.
- **Storage benchmark:** `build/bench_applog` on denver (Linux 5.14,
  20 CPUs, local ext4 `/tmp`), same compiler flags as the hub (no `-O`).
  Four runs: `evaluation/final_run1.txt`, `final_run2.txt`,
  `final_run3.txt` (10 recovery repetitions each) and
  `final_reps100.txt` (100 recovery repetitions). Each run has an idle
  phase and a loaded phase (one busy-loop worker process).

## 2. Latency under idle and loaded CPU

**Storage-operation latency (denver).** Ranges across the four
runs, in microseconds:

| Operation | Idle median | Idle p99 | Loaded median | Loaded p99 |
|---|---|---|---|---|
| `applog_append` (no fsync) | 0.7-1.3 | 1.0-2.4 | 0.8-0.9 | 1.1-1.8 |
| `fsync` every 30 records | 468-558 | 552-948 | 455-471 | 501-588 |

An append only hands 32 bytes to the OS, so it takes about 1 us. The
cost of making data durable is the fsync, about 0.5 ms. The single
load worker did not slow either one down (load/idle ratios for the
fsync median were 0.84-0.97x). This measures only the storage
operations, not the path from sensor to disk.

**End-to-end (reader to hub to log, Pi).** TODO (Rishab): latency
distribution (n, median, p95, p99, max) idle and with CPU load, and how
it was measured.

## 3. CPU and memory per process

Available from the logs: the hub heartbeat has `rss_kb` (current
VmRSS) and `cpu=` (total user + system CPU seconds since start). CPU
utilization is 100 x Δcpu / Δtime between two heartbeats, both in
seconds. The supervisor heartbeat has `rss_kb` for itself and for each
child. **No CPU time is logged for the supervisor or the readers.**

TODO (Rishab): RSS table and plot from the heartbeats, hub CPU % from
the `cpu=` change, and how reader and supervisor CPU was measured if it
was measured another way (e.g. `ps` or `top`), or state that it was not
measured.

## 4. Domain metric: sustained sample rate and completeness

The Si7021 reader produces two streams (humidity and air temperature,
from one measurement every 30 s). The DS18B20 reader produces one
(surface temperature, every 30 s). Over a run of length T, each of the
three streams should produce T / 30 s readings. **Completeness** is
received / expected for each stream. The hub heartbeat accounts for
what was missing: `gaps` and `lost` (sequence-number gaps and the
readings lost in them), `resets` (reader restarts), `unpaired`
(humidity without a matching air temperature), `rejected` (invalid
messages) and append failures.

TODO (Rishab): expected vs received per sensor, completeness %, the
counter values from the final heartbeat, and the sustained sample rate.

## 5. Fault injection

**Provisional:** these rows follow the failure modes in the current
DESIGN.md, which is not finalized yet. The table will be updated if
that list changes.

| Failure mode | How it was injected | Result |
|---|---|---|
| Si7021 error | TODO (Rishab) | TODO (Rishab) |
| DS18B20 error | TODO (Rishab): DS18B20 data wire removed | TODO (Rishab) |
| Stale sensor | TODO (Rishab) | TODO (Rishab) |
| Reader crash | TODO (Rishab): `kill -9` of a reader | TODO (Rishab) |
| Hub crash | TODO (Rishab): `kill -9` of the hub | TODO (Rishab) |
| Lost readings | TODO (Rishab) | TODO (Rishab) |
| Power outage | **Simulated only:** last record cut to 16 of 32 bytes | Recovered every time (see below) |
| Storage write failure | **Simulated only:** file size capped with `RLIMIT_FSIZE` | Partial record removed (see below) |

TODO (Rishab): a short log excerpt under each Pi row (error, stale,
degraded, restart, recovered lines).

**Power outage (simulated).** No real power cut was done. The benchmark
appends one more record, truncates the file 16 bytes short (half a
record), and reopens it. In every repetition (100 per size in
`final_reps100.txt`) `applog_open` kept all complete records, removed
exactly 16 bytes, and every recovered record matched what was written.
Unit tests also cover a bad checksum, a bad magic number, damage in the
middle of the file, and appending after recovery. This does not
reproduce a real power loss (warm page cache, no lost OS buffers).
TODO (Rishab): the hub `recovery: records_kept=N bytes_truncated=M`
line from a restart in the soak logs, if there is one.

**Storage full (simulated).** `test_partial_write_is_removed` and
`test_prune_disk_full` lower `RLIMIT_FSIZE` so a write fails partway
with `EFBIG`. `applog_append` returns -1, the partial record is
truncated, and the log stays valid; a failed prune leaves the log
unchanged. This simulates a write failure; it is not a real full disk
(`ENOSPC`). TODO (Rishab): hub log line if an append failure happened.

## 6. Mechanism D: custom storage

- **Batching.** fsync after every 30 records instead of every record
  was 23.6-27.7x cheaper per record idle and 28.1-30.4x cheaper loaded
  (cost per record about 18-22 us vs 479-553 us idle). Thirty records
  is the design rate: 3 samples every 30 s, fsync every 5 minutes.
- **Recovery time** (`final_reps100.txt`, 100 repetitions):

  | Log size | Idle median | Idle p99 | Loaded median | Loaded p99 |
  |---|---|---|---|---|
  | 10,000 records (0.3 MiB) | 7.30 ms | 7.78 ms | 7.25 ms | 7.85 ms |
  | 259,200 records (30 days, 7.9 MiB) | 176.9 ms | 181.9 ms | 178.5 ms | 184.0 ms |

  In our denver experiments, recovery of a 30-day log (259,200
  records) completed in under 0.2 s (p99 184.0 ms). Times on the Pi's
  SD card may differ.
- **Correctness.** `tests/test_applog.c` has 27 tests, 764 checks,
  0 failed (append and read-back, record layout, recovery cases,
  partial writes, retention/prune including crash after rename and
  out-of-order timestamps). After every benchmark experiment every
  record was checked field by field.
- **Variability.** Run 2 had single fsyncs of 9.8 ms (idle) and
  13.4 ms (loaded), far above the ~0.5 ms median. Other activity on
  denver's shared disk is a possible cause; we did not confirm it.
- **Memory and sanitizer checks (denver).** The complete test suite
  (all seven test programs) passed all 7,996 checks both in a normal
  build and under `make asan` (AddressSanitizer + UBSan, GCC 15.2.0).
  Valgrind (`--leak-check=full --error-exitcode=1`) also passed for the
  storage unit tests, the benchmark statistics tests and the quick
  storage benchmark, with no reported memory errors or leaks.
- **Memory checks (Pi).** ASan failed during initialization on the Pi
  (an apparent address-space limitation, with both GCC and Clang), so
  Valgrind is used there instead. TODO (Rishab): Valgrind result on the
  Pi (not yet confirmed).

## 7. Mechanism E: multi-process architecture

TODO (Rishab): restart counts and backoff seen in the supervisor log,
time from a crash to the restarted process sending again, readings lost
around each restart (sequence gaps), evidence that the slow DS18B20
did not delay the Si7021 stream, and IPC numbers.

## 8. Limitations

- Storage numbers are from denver, not the Pi. The SD card will have
  different fsync times. fsync times also varied between runs on
  denver; other activity on its shared disk is a possible cause.
- The load test used one busy worker on 20 CPUs, so there was little
  contention.
- Power-loss recovery was only tested with a simulated cut-off write.
  No real power cut was performed.
- Storage-full was only tested with `RLIMIT_FSIZE`, not a full disk.
- Readings not yet fsynced (up to 5 minutes, about 30 records) can be
  lost in a real power loss.
- Recovery truncates at the first bad record, so damage in the middle
  of the log also drops the good records after it.
- Analysis / Mechanism E: `wet_hours` and the risk level are kept only
  in hub memory (`mold_init` at hub startup). After a hub restart they
  start again at 0 and OK; a reader restart does not reset them.
- TODO (Rishab): Pi and Mechanism E limitations.

## 9. Reproducing the storage results

On denver, with one compiler for everything:

```
export PATH=/usr/local/gcc/15.2.0/bin:$PATH LD_LIBRARY_PATH=/usr/local/gcc/15.2.0/lib64
make clean
make test                                               # includes test_applog: 764 checks
make bench BENCH_ARGS="--dir /tmp"                      # like final_run1-3
make bench BENCH_ARGS="--dir /tmp --recover-reps 100"   # like final_reps100
```

Do not run the benchmark on the Pi while the soak test is running.
