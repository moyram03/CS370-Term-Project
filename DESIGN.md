# Design Document - M&R (Moises Ramirez, Rishab Karki)

## Architecture
Our system uses a Raspberry Pi 4 Model B connected to two sensors: an Adafruit Si7021 humidity and air temperature sensor and a waterproof DS18B20 temperature sensor. The Si7021 measures the air near the washing machine and the DS18B20 is attached to a surface, such as the door gasket or a nearby wall. The readings are combined to estimate conditions that can encourage mold or mildew growth, which can affect health or damage property.

The system uses separate processes to collect data from each sensor and send the readings to a central hub process, which does the analysis and keeps the storage. A supervisor process starts the other three and restarts any that stop. The data is saved locally so users can review current and previous conditions.

```
                         supervisor
              (fork/execv, waitpid, restart with backoff)
          +----------------+----------------+
          |                |                |
          v                v                v
   ds18b20_reader     si7021_reader        hub ------> hub.log (append-only)
          ^                ^                ^    3 records x 32 B every 30 s
          |                |                |    fsync every 300 s
  sysfs 1-Wire       /dev/i2c-1             |    prune every 24 h
  28-*/w1_slave      (i2c-dev, 0x40)        |
          ^                ^                |---> stdout: status line every 30 s
          |                |                |---> stderr: events, heartbeat every 3600 s
       DS18B20          Si7021              |
   (surface temp)   (RH + air temp)         |
          |                |                |
          | 1 sample/30 s  | 2 samples/30 s |
          +-------+--------+                |
                  |  AF_UNIX SOCK_STREAM    |
                  +--------> hub.sock ------+
                     24-byte sample_t messages
```

Every process is single-threaded. The readers sleep until their next 30-second reading. The hub and the supervisor each run one `pselect` loop, with SIGINT and SIGTERM (and SIGCHLD for the supervisor) blocked except inside `pselect`. Concurrency comes from the separate processes, so the slow DS18B20 read does not delay the Si7021.

Kernel interfaces used:
- **I2C:** `open("/dev/i2c-1")`, `ioctl(I2C_SLAVE, 0x40)`, `read`/`write` (Si7021).
- **1-Wire:** sysfs files `/sys/bus/w1/devices/28-*/w1_slave` from the kernel w1 driver (DS18B20).
- **IPC:** Unix domain stream socket (`socket`, `bind`, `listen`, `accept`, `connect`).
- **Processes:** `fork`, `execv`, `waitpid`, `setpgid`, `kill`, signals, and `prctl(PR_SET_PDEATHSIG)` on Linux.
- **Storage:** `open(O_APPEND)`, `write`, `fsync`, `ftruncate`, `rename`, and an `fsync` of the directory.
- **Monitoring:** `/proc/self/status`, `/proc/<pid>/status`, `getrusage`.

`molddet` is a single-process version that was used in M3 before the hub existed. It is still built, and its `--dump` option prints the records in a log file.

## Mechanism Mapping
### Mechanism D - Custom storage layer
Our system stores every reading in an append-only binary log file (`src/store/applog.c`). Each record has a magic number, the reading, and a CRC32 checksum. The hub calls `fsync()` every 5 minutes instead of after every record. On startup, the log is checked and cut off at the first incomplete or damaged record. Readings older than 30 days are removed. This fits our problem because the device runs unattended, can lose power at any time, and users need weeks of history to see how long an area stayed damp.

### Mechanism E - Multi-process system
Our system has one process per sensor (`ds18b20_reader`, `si7021_reader`), a hub (`hub`), and a supervisor (`supervisor`). The readers send their readings to the hub over a Unix domain socket. The hub checks, stores, and analyzes them. The supervisor restarts any process that stops. This fits our problem because a failure in one sensor or process should not stop the rest of the device, nobody is watching it, and the DS18B20 is slower than the Si7021, so the two sensors should not wait for each other.

We do not use mechanism F (high rate sampling pipeline). Mold risk changes over hours, so one reading every 30 seconds is enough.

## Mold-Risk Analysis
Mold grows on surfaces, so the hub estimates the humidity at the surface instead of using the air humidity alone (`src/analysis/mold.c`):

- **Dew point** of the air, from the air temperature and RH (Magnus formula).
- **Surface RH** = air RH x e_s(air temp) / e_s(surface temp), clamped to 0-100 %. A surface cooler than the air has a higher RH than the air.
- **Condensation** when the surface temperature is at or below the dew point.
- **Favorable** when the surface RH is at least 80 % and the surface temperature is from 5 to 40 °C.
- **Wet hours** go up by the time elapsed while conditions are favorable, twice as fast when the surface RH is at least 90 %, and go down by 0.5 hours per hour when conditions are not favorable (never below 0). The time step is capped at 300 s, so time nobody measured (a crash or an outage) is not counted.
- **Risk level** with hysteresis: OK → WATCH at 6 wet hours, back to OK below 3; WATCH → RISK at 24 wet hours, back below 12. The level does not flap around a single threshold.
- **Missing data:** without a usable surface reading, the air temperature is used in its place, the result is marked `degraded`, and condensation is never reported. Without air data nothing can be computed, and the hub prints `no air data`.

All thresholds are starting values in `mold.h`, to be tuned with real data. The device estimates conditions favorable to mold; it does not detect mold.

## Failure Modes
Every hub log line starts with `hub: <time>:`, every supervisor line with `supervisor: <time>:`, and every reader line with its name and time. The times are local ISO 8601 with the UTC offset.

| Failure | Detection | Response | Expected log output |
|---|---|---|---|
| Si7021 error | I2C open/read fails, CRC is bad, value is out of range, or there is no reply within 100 ms | Both samples of the cycle are sent with an error status; the bus is closed and reopened next cycle; the DS18B20 keeps running; the hub prints `no air data` | `si7021_reader: <time>: sensor error: ...`, then `sensor recovered` |
| DS18B20 error | No `28-*` device, bad CRC, 85000 power-on value, all-zero scratchpad, or out-of-range value | Sample sent with an error status; the device is searched for again next cycle; the hub runs in degraded mode | `ds18b20_reader: <time>: sensor error: ...`, then `sensor recovered` |
| Stale sensor | The hub has had no OK sample from a sensor for 90 s (`--stale`) | Logged once; the surface reading is no longer used, so analysis is degraded until an OK sample arrives | `sensor ds18b20 stale, degraded`, then `sensor ds18b20 recovered` |
| Reader crash | The supervisor's `waitpid` returns the child | Restarted per the backoff below; the hub sees `seq` reset to 0 | `si7021_reader (pid N) killed by signal 9 (SIGKILL) after Xs`, `restarting si7021_reader now` or `... in Ns (K quick deaths in a row)`, hub `si7021: reader restarted (seq N -> 0)` |
| Hub crash | The supervisor's `waitpid`; the readers' sends fail | The hub is restarted; the readers drop samples and reconnect by themselves; the new hub replaces the stale socket and recovers the log | readers `hub unavailable (...)`, then `hub reconnected`; hub `removed stale socket ...`, `recovery: records_kept=N bytes_truncated=M` |
| Lost readings | Gap in a stream's `seq` | Counted in `gaps=` and `lost=` in the heartbeat | `ds18b20: N samples lost (seq a -> b)` |
| Power outage | On startup `applog_open` scans every record | The log is truncated at the first incomplete or bad record, and data collection resumes | `recovery: records_kept=N bytes_truncated=M` |
| Storage write failure (e.g. disk full) | `applog_append` or `applog_sync` returns -1 | The partial record is removed; the hub keeps running and analyzing and tries every new sample again; failures are counted | `log append failed: <error>` once, then `log append recovered`; `log sync failed` / `log sync recovered`; `append_failures=` in the heartbeat |

**Restart backoff.** A process that dies after running less than 10 s is a "quick death". Quick deaths in a row wait 1, 2, 4, 8, 16, then 30 s (the cap) before the restart. A run of 60 s or more clears the count. A run of 10-60 s restarts at once. A failed exec (exit 127) counts as a quick death. A hub restart does not restart the readers. On Linux, children get SIGTERM if the supervisor itself is killed, so no old hub is left holding the socket.

## Storage and Data
Each reader takes one reading every 30 seconds. One Si7021 measurement gives two samples (humidity and air temperature), and the DS18B20 gives one, so the hub writes 3 records every 30 seconds.

Every reading is a 24-byte `sample_t`: `timestamp_ms` (int64), `seq` (uint32), `value` (float), `sensor` (1 = humidity, 2 = surface temperature, 3 = air temperature), `status` (OK, read error, or timeout), and 6 reserved zero bytes. `seq` counts every reading of a reader process, including failed ones, starting at 0. A gap means lost readings and a reset to 0 means the reader restarted.

Each log record is exactly 32 bytes: `[magic "MOLD" 4 B][sample_t 24 B][CRC32 of the first 28 bytes, 4 B]`, little-endian, with no file header. New records are appended with `O_APPEND`, so earlier data is never overwritten.

The hub calls `fsync()` every 5 minutes (`--sync-every 300`), which is about 30 records. If the Pi loses power, up to 5 minutes of readings may be lost. On startup, the log is scanned from the beginning and truncated at the first incomplete record or bad magic/CRC, then synced. Damage in the middle of the file therefore also drops the good records after it.

Retention keeps 30 days. The hub calls `applog_prune` at startup (before it accepts readers) and then every 24 hours. It copies the records to keep into `hub.log.tmp`, syncs it, and renames it over the log, so a crash during pruning leaves either the old log or the new one. The Pi has no real-time clock, so if the clock is before 2025-01-01 the prune is skipped and retried in an hour. 30 days is about 259,200 records, or 7.9 MiB.

The wet hours and risk level are kept only in the hub's memory. After a hub restart they start again at 0 and OK, even though the readings are still in the log. A reader restart does not reset them.

## Constraints and Substitutions
Our system uses a Raspberry Pi 4 Model B with an Adafruit Si7021 and a waterproof DS18B20, as planned. No sensors were substituted. The Si7021's own temperature reading is used as the air temperature, and the DS18B20 is used as the surface temperature.

- The DS18B20 is slower than the Si7021. Each sensor has its own process, so it does not block the other.
- During testing, heat from the Pi raised the Si7021 air temperature by about 4 °C. The Si7021 is placed 20-30 cm from the Pi.
- With its data wire disconnected, the DS18B20 could return an all-zero reading with a valid CRC. The parser rejects it instead of reporting 0 °C.
- The Pi needs constant power. During an outage nothing is collected, and readings not yet synced can be lost.
- The Pi has no real-time clock, so timestamps depend on the system clock being set, and retention checks for it.
- AddressSanitizer fails to start on the Pi, so we use Valgrind there and ASan on the CSU Linux machines.
- Much of the code was developed on macOS and the CSU Linux machines. The Si7021 reader's socket path was checked off the Pi with a stub I2C layer; the real I2C path needs the Pi. The supervisor's Linux-only orphan protection was not checked on macOS.

## Evaluation Plan
Results go in `EVALUATION.md`. The targets below are what we aim for.

| What | Method | Target |
|---|---|---|
| Sustained sample rate and completeness | 48-hour run under the supervisor; compare the readings received per stream with the expected count (5,760 per stream in 48 h), using the hub heartbeat counters (`received`, `gaps`, `lost`, `resets`, `unpaired`, `rejected`) | At least 99 % of expected readings for each stream |
| Slow DS18B20 does not delay the Si7021 | Si7021 sequence numbers and timestamps during the run | Si7021 readings every 30 s with no gaps caused by the DS18B20 |
| Storage cost | `make bench`: append, fsync per record, fsync per 30 records, idle and with CPU load | Batched fsync much cheaper per record than fsync per record |
| Recovery after an interrupted write | Benchmark cuts the last record to 16 of 32 bytes and reopens the log (simulated, not a real power cut); unit tests for bad CRC, bad magic, mid-file damage | All complete records kept every time; 30-day log recovered in under 1 s |
| Storage full | Unit tests that limit the file size with `RLIMIT_FSIZE` | Partial record removed and the log stays valid |
| Sensor failure | Disconnect the DS18B20 data wire during a run, then reconnect it | Error logged, `stale, degraded` within 90 s, `recovered` after reconnecting |
| Process crash | `kill -9` of each reader and of the hub | Restarted per the backoff schedule, readers reconnect, hub logs the restart and recovery |
| CPU and memory | Hub and supervisor heartbeats (`rss_kb` for every process, `cpu=` for the hub) | Memory stays flat over 48 hours |
| Correctness | `make test`; `make asan` on CSU Linux; Valgrind on the Pi | All tests pass, no memory errors or leaks |

## Ownership Map
This is how the work was actually divided, based on our commits.

### Moises Responsibilities
- Custom storage layer (Mechanism D): `applog` log format, append, recovery, and 30-day retention (`applog_prune`), with tests.
- Storage benchmark and its statistics helper.
- Problem memo, README, and the storage sections of the evaluation.

### Rishab Responsibilities
- Multi-process system (Mechanism E): Unix socket IPC, the hub, and the supervisor with its restart policy, with tests.
- Sensor readers for the Si7021 and DS18B20, with their parsers and tests.
- Mold analysis code and tests, the single-process `molddet`, and connecting retention to the hub.

### Shared Responsibilities
- Connect and test both sensors with the Raspberry Pi.
- Review the mold analysis logic (written by Rishab, reviewed by Moises).
- Integrate the storage and multi-process systems.
- Run the 48-hour test and complete the final documentation.

## AI-Use Plan
We use Claude Code to help us develop and test our project: understanding C and Linux system calls, troubleshooting errors, and writing code and tests for the storage, sensor, and multi-process parts.

`CLAUDE.md` gives Claude Code our rules: plan first and wait for approval before multi-file changes, a change is only done when `make test` passes, never weaken or delete a test to make it pass, and do not change another member's code (such as `src/store/`) without asking.

Both team members review and test any code generated with AI to make sure we understand how it works and that it meets the project requirements.

We keep copies of our Claude Code transcripts (`process/moises/` and `process/rishab/`) to document how AI was used throughout the project.

## Changelog: What the M2 Design Got Wrong
- **Mechanism F → E.** Our first memo (2026-09-22) chose F (high rate sampling pipeline) and D. By the M2 design (2026-10-27) we had replaced F with E, because reliable unattended monitoring matters more for mold than a high sample rate.
- **Simple thresholds → surface-based analysis.** The memo planned to check whether the humidity was high enough and whether the temperature was in the mold range. On 2026-10-29 we added the Si7021 air temperature as a third reading and built the dew point, surface RH, condensation, wet-hour, and hysteresis logic, because mold depends on the surface and on how long it stays damp, not on one reading.
- **Record format.** M2 said each reading would hold a timestamp, temperature, and humidity. Each sensor value is its own 32-byte record with a sequence number, a status, and a CRC32.
- **Storage full.** M2 said the system would stop saving until space was available. The hub keeps running, tries every new sample again, logs the failure once and the recovery once, and counts failures.
- **Stale and degraded operation.** M2 only said the system would keep collecting from the other sensor. The hub now detects a sensor with no OK reading for 90 s, logs it, runs the analysis degraded, and logs recovery.
- **Restarts.** M2 said the supervisor restarts processes. It also backs off on repeated quick deaths, so a broken binary does not restart in a tight loop.
- **Retention.** M2 planned 30-day retention. It is now implemented (2026-12-07), with a safe rename and a check for an unset clock.
- **Missing limitation.** M2 did not say that analysis state is lost on a restart. Wet hours and the risk level reset when the hub restarts.
