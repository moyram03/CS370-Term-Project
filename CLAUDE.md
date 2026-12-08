# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project status

The repository contains a problem memo (`README.md`), a design document (`DESIGN.md`), and the source tree. The storage layer (Mechanism D) is implemented and tested: `src/common/sample.h`, `src/store/applog.{c,h}`, and `tests/test_applog.c`. The mold analysis interface is in `src/analysis/mold.h`; `mold_sat_vapor_hpa`, `mold_dew_point_c`, `mold_surface_rh`, `mold_init`, and `mold_update` are implemented and tested. `mold_update` accumulates wet hours and runs the OK/WATCH/RISK level state machine with enter/exit hysteresis. The sensor readers are implemented, and `src/app/molddet.c` ties the sensors, storage, and mold analysis together in one process. The sensor readers send their samples to the hub over a Unix socket (`--hub`, using `src/common/ipc.{c,h}`), and `src/hub/hub.c` receives them, runs the mold analysis, and writes the log. The supervisor is still an empty placeholder and is being worked on separately.

## Build and test

```
make test    # build and run all tests (build/test_applog, test_mold, test_sensors, test_ipc, test_hub)
make asan    # same tests under AddressSanitizer + UBSan (build/asan/); does not run on the Pi kernel
make         # build only (also builds build/ds18b20_reader and build/hub, and build/si7021_reader and build/molddet on Linux)
make clean   # remove build/
```

The Makefile compiles with `gcc -std=c17 -Wall -Wextra -Werror`, so any warning fails the build. Build output goes to `build/`, which is git-ignored. `make test` runs every test binary even if an earlier one fails, and fails if any did. The storage, mold, and DS18B20 parser tests are wired up so far; add targets for the other components as their code lands. On the Pi, run `valgrind --error-exitcode=1 --leak-check=full -q build/<test>` on the five test binaries (`test_applog`, `test_mold`, `test_sensors`, `test_ipc`, `test_hub`) instead of `make asan`.

`DESIGN.md` is the source of truth for architecture and requirements; where it differs from `README.md` (e.g. mechanism choices), follow `DESIGN.md`.

## Project overview

CS370 term project by Moises Ramirez and Rishab Karki: an embedded IoT device that monitors a washing machine area for conditions (warmth + humidity) that promote mold/mildew growth, since a phone cannot take these measurements continuously and unattended.

- **Hardware**: Raspberry Pi 4 Model B with an Adafruit Si7021 (humidity) and a waterproof DS18B20 (digital temperature). Humidity indicates mold-favorable conditions; temperature is checked against the mold-growth range to confirm.
- **Language**: C.
- **Primary risk**: unreliable temperature/humidity readings leading to false positives.

## Mechanisms (from DESIGN.md)

- **D — Custom storage layer**: append-only log file of timestamped readings, stored locally on the Pi. Readings every 30 seconds, `fsync()` every 5 minutes, 30-day retention. On restart, scan for incomplete records and recover valid data (power-loss recovery).
- **E — Multi-process system**: a separate process per sensor sends readings to a central hub process that handles analysis and storage. A supervisor monitors the processes and restarts any that stop. Sensors run asynchronously so the slow DS18B20 does not block the Si7021.

The README's original guess of mechanism F (high rate sampling pipeline) was replaced by E.

## Code layout

Implemented:

- `src/common/sample.h` — shared reading type `sample_t` (see below)
- `src/store/applog.{c,h}` — append-only log and recovery (Mechanism D)
- `tests/test_applog.c` — storage tests (append/read-back, record layout, recovery, partial writes, `read_all`)
- `Makefile`, `.gitignore` (ignores `build/` and `*.log`)

Rishab's sessions write these:

- `src/common/ipc.{c,h}` — sensor-to-hub messaging over an `AF_UNIX` `SOCK_STREAM` socket (macOS has no `SOCK_SEQPACKET` for Unix sockets). A message is exactly one raw `sample_t` in native byte order (same machine only). `ipc_connect(path)` rejects a NULL/empty path (`EINVAL`) or one that does not fit `sun_path` (`ENAMETOOLONG`, 104 bytes on macOS and 108 on Linux including the NUL), connects non-blocking (a full hub backlog gives `EAGAIN` instead of hanging), and sets close-on-exec, a 1 s `SO_SNDTIMEO`, and no SIGPIPE (`SO_NOSIGPIPE` on macOS, `MSG_NOSIGNAL` on Linux). `ipc_send_sample(fd, &s)` does a full write, retries EINTR and partial writes, and gives up after about 1 s for the whole message (`IPC_SEND_TIMEOUT_MS`); after any failure the caller must close the connection, because a partial message may be on the wire. For the hub: `ipc_rx_t` (one per connection) with `ipc_rx_feed(rx, data, len, fn, ctx)`, which accumulates bytes and calls `fn` once per complete `sample_t` (any chunking, down to 1 byte at a time; `fn` returns nonzero to stop), and `ipc_rx_pending()`. The hub must drop a connection's incomplete bytes when it closes; there is no framing or resync. For the readers: `ipc_client_t` / `ipc_client_send(c, samples, n)` makes one connect attempt per call, sends `n` samples in order, closes and drops on any failure, and returns `IPC_OK`, `IPC_RECOVERED` (log "hub reconnected"), `IPC_DOWN_NEW` (log "hub unavailable") or `IPC_DOWN` (quiet). `ipc.c` never prints. There is no `ipc_listen` yet; that belongs to the hub.
- `src/common/logtime.{c,h}` — `log_timestamp(t, buf, size)` writes local time in ISO 8601 with the UTC offset (e.g. `2026-12-07T18:54:40-07:00`); use it for every log line so reader, hub, and supervisor logs line up. (`molddet` does not use it yet: its status lines carry `ts=<epoch ms>` and its stderr logs have no timestamp.)
- `tests/test_ipc.c` — tests for `ipc` (1000-sample byte-for-byte round trip, reassembly 1 byte at a time and in uneven chunks, missing/stale socket and a 1000-iteration fd-leak check, send after the peer closed with SIGPIPE at its default action, path-length boundaries, a stuck peer giving up within 3 s, `ipc_client_t` reconnect cycle) and for `log_timestamp` (fixed `TZ` values, including a half-hour offset)

- `src/analysis/mold.{c,h}` — logic combining both readings to flag mold-favorable conditions (shared; Moises reviews). Pure computation: inputs must be finite, and the hub only passes readings whose status is `SAMPLE_OK`. Math, `mold_init`, and `mold_update` (wet-hour accumulation plus level state machine) done. With no surface reading, `degraded` is set and condensation is never reported.
- `tests/test_mold.c` — tests for the mold math, wet-hour accumulation, and the level state machine
- `src/sensors/ds18b20.{c,h}` — DS18B20 support. `ds18b20_parse` is a pure parser for the `w1_slave` text: `SAMPLE_OK` with the temperature, or `SAMPLE_ERR_READ` for a bad CRC verdict, missing/malformed `t=`, the 85000 power-on value, out-of-range values, an all-zero scratchpad (stuck-low data line), or short/NULL input. `ds18b20_find` returns the `w1_slave` path of the smallest-named `28-*` entry in a 1-Wire folder (ignoring `00-*` ghosts such as `00-400000000000` and `00-800000000000`). `ds18b20_read` reads that file into a bounded buffer and parses it.
- `src/sensors/ds18b20_reader.c` — the temperature sensor process: every `--interval` seconds (default 30) it finds the device (re-finding after any failure so replugging works), reads it, fills a `sample_t` (`SENSOR_DS18B20_TEMP`, `seq` incremented on every reading including failures), and prints one line per sample to stdout when run without `--hub`. Flags: `--w1-dir` (default `/sys/bus/w1/devices`), `--interval`, `--once`, `--hub PATH`. With `--hub`, each sample is sent to the hub's socket instead of printed (a path that is empty or too long exits 2). If the hub is missing or the connection breaks, the reader closes the connection, logs `hub unavailable (<reason>)` once with a `log_timestamp` timestamp, drops the sample (`seq` still counts it, so the hub sees the gap), and reconnects on the next cycle, logging `hub reconnected` once. Exits cleanly on SIGINT/SIGTERM. With `--once` the exit status is 0 for an OK reading that was delivered to the hub (if `--hub`) and 1 otherwise; 2 is bad arguments.
- `src/sensors/si7021.{c,h}` — Si7021 pure functions, no I2C (that is in `si7021_i2c`). `si7021_crc8` (polynomial 0x31, initial value 0x00). `si7021_parse_rh` takes the 3-byte reply (MSB, LSB, CRC): bad CRC gives `SAMPLE_ERR_READ`, otherwise RH = 125·code/65536 − 6 with the 2 status bits masked, clamped to 0–100. `si7021_parse_temp` takes the 2-byte reply to command 0xE0 (no CRC): T = 175.72·code/65536 − 46.85 with the status bits masked, and anything outside −40..125 °C is `SAMPLE_ERR_READ` (rejected, not clamped). Outputs are left untouched on any error, and NULL arguments give `SAMPLE_ERR_READ`. The CRC is confirmed against live sensor readings on the Pi (every live humidity reply passed it).
- `tests/test_sensors.c` — tests for the DS18B20 parser, `ds18b20_find`, and `ds18b20_read` (the last two against a fake 1-Wire folder in a temp directory), and the Si7021 CRC and parsers
- `src/sensors/si7021_i2c.{c,h}` — Si7021 I2C access through Linux i2c-dev (Linux only, no unit test since it needs hardware; checked on the Pi). `si7021_open(bus)` opens the bus and addresses 0x40; `si7021_close(fd)`; `si7021_read(fd, &rh, &temp)` sends 0xF5 (humidity, no hold), waits 25 ms, then retries the 3-byte read every 5 ms while the sensor NACKs (`EREMOTEIO` or `ENXIO`) up to 100 ms after the command (`SAMPLE_ERR_TIMEOUT`), then sends 0xE0 and reads the 2-byte temperature from the same measurement. Any other failure is `SAMPLE_ERR_READ`. Outputs are only written on `SAMPLE_OK`, both together. EINTR is retried.
- `src/sensors/si7021_reader.c` — the humidity/air-temperature sensor process, same structure as `ds18b20_reader.c`: every `--interval` seconds (default 30) it opens the bus if needed, takes one reading, and prints two lines to stdout (`sensor=si7021_rh`, then `sensor=si7021_temp`) when run without `--hub`. Both samples share one `seq` counter (n and n+1, failures counted too). If the reading fails, both samples get the same error status, because the temperature comes from the humidity measurement, and the bus is closed so the next cycle reopens it. Errors and recovery are logged to stderr once each. Flags: `--bus` (default `/dev/i2c-1`), `--interval`, `--once`, `--hub PATH`. `--hub` works as for `ds18b20_reader`, except both samples of a cycle go in one `ipc_client_send` call, so there is one connect attempt per cycle and a failed first send drops the second sample too. Exit codes as for `ds18b20_reader` (with `--once`, 1 if either sample failed or was not delivered). The `--hub` path was checked on macOS only by building the reader against a throwaway I2C stub; the real I2C path still needs the Pi.

- `src/hub/hub_state.{c,h}` — the hub's decisions as pure logic (no I/O, no clocks; the caller passes monotonic nanoseconds): `hub_sample_valid` (known sensor 1–3, status 0–2, reserved bytes 0, finite value if OK); sequence checking per **reader stream**, not per sensor (the Si7021 reader uses one counter for humidity n and air temp n+1, so those two are one stream; the DS18B20 is the other): `HUB_SEQ_FIRST` (a baseline only), `OK` (also across the 32-bit wrap), `GAP` (with the count lost), `RESET` (seq 0, "reader restarted"), `BACKWARDS`; pairing (a humidity sample waits for the air temp sample with `seq` one higher; unmatched samples are counted in `unpaired`); per-sensor OK/error counts and last-seen/last-OK times; staleness (`hub_state_tick`: no OK sample for `--stale` seconds, or since hub start if never, is stale once; the next OK sample reports `recovered`); `hub_state_surface` (usable only if the latest DS18B20 sample is OK and younger than `--stale`); `hub_state_dt`; and `hub_parse_vmrss_kb` for `/proc/self/status`.
- `tests/test_hub.c` — tests for `hub_state` (validation, pairing, gaps, resets and wrap, stale and recovery, never-seen sensors, healthy sensors never stale, surface freshness, stale surface giving `degraded` through `mold_update`, `dt`, counters, VmRSS parsing)
- `src/hub/hub.c` — the hub (Mechanism E). Flags: `--sock PATH` (default `./hub.sock`), `--log PATH` (default `./hub.log`), `--sync-every` (300), `--heartbeat` (3600), `--stale` (90), all seconds above 0 and at most 86400; bad arguments exit 2. Startup logs a line with pid, commit hash (the Makefile passes `git describe --always --dirty`, rebuilt every time; `-dirty` means uncommitted changes) and config, opens the log (`recovery: records_kept=N bytes_truncated=M`), then sets up the socket: a leftover path is removed only if it is a socket and nothing answers on it (a live hub on it, or a non-socket file, is a fatal error, exit 1); the socket is created mode 0600. One `pselect` loop over the listener and up to 8 clients (extra connections are accepted and closed), one `ipc_rx_t` per client, SIGINT/SIGTERM blocked except inside `pselect` like the readers. Each sample is validated (an invalid one drops that connection), appended to the log (an append failure is logged once and does not stop the hub), tracked by `hub_state` (gaps log the count lost, a reset logs `reader restarted`), and a complete humidity + air temp pair runs `mold_update` (`have_air` only if both are OK, `have_surface` per `hub_state_surface`, `dt` = monotonic seconds since the last successful update) and prints a timestamped status line on stdout (molddet's line with a `log_timestamp` prefix, or `no air data`). A timer logs `sensor <name> stale, degraded` and `sensor <name> recovered` once each; clients are logged on connect and disconnect (named by the sensors they have sent). The heartbeat (every `--heartbeat` and at shutdown) logs uptime, pid, memory, CPU, clients, samples received and appended, append failures, rejected, gaps, lost, resets, unpaired, syncs, level, wet hours, degraded, and per sensor OK/error counts, last-seen age and last-OK age; memory is `rss_kb` (current VmRSS) on Linux and `rss_peak_kb` (peak, from getrusage) elsewhere. `applog_sync` runs every `--sync-every`. Shutdown: final heartbeat, close clients, `applog_close`, unlink the socket, `shutdown: clean` (exit 0; a failure to close the log or remove the socket logs `shutdown: with errors` and exits 1). Event logs go to stderr, each with a timestamp. Checked on macOS with the readers (the Si7021 reader built against a throwaway I2C stub): reader kill and restart (stale, degraded, restarted, recovered), `kill -9` of the hub (stale socket replaced, recovery report, readers reconnect), clean shutdown. **Known limitations:** the first sample of each stream after a hub restart is only a baseline, so samples the readers lost while the hub was down are not counted as a gap; `wet_hours` and the level are not saved, so they restart at 0 and OK with the hub (as in `molddet`); 30-day retention (`applog_prune`) is not wired in yet.
- `src/app/molddet.c` — single-process mold detector (Linux only, `build/molddet`; no unit test since it needs hardware; checked on the Pi). It stands in for the hub and the sensor processes until Mechanism E exists. Startup: `applog_open(--log, default ./molddet.log)` and prints `recovery: records_kept=N bytes_truncated=M`; an open failure exits 1. Every `--interval` seconds (default 30) it reads the Si7021 (bus `/dev/i2c-1`, reopened after any failure) and the DS18B20 (`/sys/bus/w1/devices`, re-found after any failure), builds three samples in the order humidity, Si7021 temp, DS18B20 temp with one shared `seq` counter (failures included, so `seq` goes up by 3 per cycle and resets to 0 on restart), and appends each; an append failure is logged to stderr once and does not stop the loop. It then calls `mold_update` (`have_air` only if both Si7021 samples are OK, `have_surface` only if the DS18B20 is OK; `dt` is monotonic seconds since the last successful update, 0 the first time) and prints one status line, or `no air data` if `mold_update` returns -1. `applog_sync` runs every `--sync-every` seconds (default 300, monotonic). SIGINT/SIGTERM stop it cleanly (`applog_close` fsyncs, exit 0). `--dump PATH` prints every record with `applog_read_all`, then `records: N`, and exits 0. **Known limitation:** `wet_hours` and the level are not saved, so they restart at 0 and OK after every restart, even though the log keeps the readings. Its small helpers (clock, `sleep_until`, name functions) are copies of those in the readers.

Still empty placeholders (owned/worked on separately; don't modify without asking):

- `src/supervisor/supervisor.c` — watches and restarts the sensor/hub processes (Mechanism E)

`src/store/` is Moises's; don't modify it without asking.

## Data format (agreed; don't change without asking)

- **`sample_t`** is exactly 24 bytes (enforced by `_Static_assert`): `int64_t timestamp_ms`, `uint32_t seq`, `float value`, `uint8_t sensor`, `uint8_t status`, `uint8_t reserved[6]` (always 0). It is shared by the sensors, hub, and storage, and written raw to disk.
- **`sensor`** is a `sensor_id_t`: `SENSOR_SI7021_HUMIDITY = 1` (relative humidity, %RH), `SENSOR_DS18B20_TEMP = 2` (surface temperature, °C), `SENSOR_SI7021_TEMP = 3` (air temperature, °C; the mold analysis combines it with the humidity to compute dew point). The struct layout is unchanged.
- **`seq`** is a per-sensor-process counter that starts at 0 when the process starts and increments on every reading, including failed reads. A gap means lost readings; a reset to 0 means the process restarted.
- **Log record** is exactly 32 bytes: `[magic "MOLD" 4B][sample_t 24B][crc32 of bytes 0..27, 4B]`, in native (little-endian) byte order, no file header.

## Storage behavior (`applog`)

- `applog_open()` always runs recovery: it scans records from the start and truncates the file at the first cut-off or bad (magic/CRC) record, then fsyncs. Damage in the middle of the file therefore also drops the good records after it; this is the chosen behavior for now and is locked in by a test.
- `applog_append()` writes with `O_APPEND` and only hands data to the OS. If a write fails partway (e.g. disk full), it truncates the partial record and returns -1 with `errno` set; the caller decides what to do.
- `applog_sync()` is just `fsync()`. The 5-minute fsync timer belongs to the hub, not to `applog`.
- `applog_read_all()` callbacks return 0 to continue or 1 to stop; it returns 0 (read everything), 1 (stopped early), or -1 (I/O error), and never modifies the file.
- `applog_prune(log, cutoff_ms, &result)` is the 30-day retention. It removes every record with `timestamp_ms < cutoff_ms`, judging each record on its own, so out-of-order timestamps are handled. The caller computes `cutoff_ms = now_ms - APPLOG_RETENTION_DAYS * APPLOG_DAY_MS`; applog never reads the clock. Steps: fsync the log, CRC-check every record (if the log was damaged since open, -1/`EIO` and nothing is removed), copy the kept records as raw bytes to `<path>.tmp` (created with `O_EXCL`, so `EEXIST` if the name is taken and nothing is overwritten), fsync it, `rename()` it over the log, switch the handle to the new file, fsync the directory. If nothing is old, the file is not touched. On -1 with `records_removed == 0` the log is unchanged; on -1 with `records_removed > 0` only the directory fsync failed, and the log is valid either way. The handle is usable after any return. `applog_open()` deletes a leftover `<path>.tmp` (a power cut before the rename). Must not run at the same time as `applog_append()` on the same log.
- Retention integration (not done yet, in the hub/molddet): prune at startup and then every 24 h (monotonic), right after `applog_sync`, and skip it when the wall clock looks unset (for example, before 2025-01-01), since the Pi has no RTC.

## Failure modes to handle

Per `DESIGN.md`: either sensor failing (keep collecting from the other sensor, retry the failed one, log error and recovery), process crash (supervisor restarts it and logs), power outage (recover valid records on boot and log restart), and full storage (report it, pause writes until space frees up, log when possible).

## Ownership

- **Moises**: Mechanism D (storage, log file, recovery, power-loss testing).
- **Rishab**: Mechanism E (multi-process system, IPC, supervisor).
- **Shared**: sensor bring-up, mold detection logic and its tests, integration, 48-hour run, final documentation.

In Rishab's sessions, Claude writes `src/sensors/` and `src/analysis/` (plus `tests/test_mold.c`). The mold logic is shared work, so Moises reviews it. `src/store/` stays Moises's.

## Workflow

- Plan first for multi-file or algorithmic changes, and wait for Rishab's approval before writing code.
- A change is only done when `make test` passes.
- Commit messages use the form `M<n>: <what>`.
- Never weaken, skip, or delete a test to make it pass.

## Style

C17; use full `if`/`else` blocks instead of the ternary `?:` operator.

## AI-use notes

Both team members review and test any AI-generated code. Keep Claude Code transcripts to document AI use.
